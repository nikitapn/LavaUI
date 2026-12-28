#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <optional>
#include <chrono>
#include <array>
#include <cassert>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

#include <vulkan/vulkan_core.h>

#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>

#include "render/render_window.hpp"
#include "render/dmabuf_image.hpp"
#include "render/png_encode.hpp"
#include "render/render_device.hpp"
#include "render/text_renderer.hpp"
#include "render/texture_manager.hpp"

RenderWindow::RenderWindow(RenderDevice &device, GLFWwindow *window,
                           uint32_t ownerId)
  : dev_{device}
  , quads_{device}
  , blur_{device}
  , windowed_{true}
  , window_{window}
  , ownerId_{ownerId}
{
  auto lease = dev_.leaseGraphicsQueue();
  queue_ = lease.queue;
  queueMutex_ = lease.mutex;
  // Both grow buffers mid-frame, and both must wait on this window's frames
  // rather than the device's — see `QuadRenderer::ensureBufferCapacity`.
  quads_.setOwner(this);
  blur_.setOwner(this);
  if (!window_) throw std::runtime_error("RenderWindow: null GLFW window");

  createWindowSurface();

  // A surface the device's queue family cannot present to would fail later
  // as an obscure present error, so say it here. In practice every surface
  // from one platform behaves the same, but "in practice" is not a guarantee
  // the spec makes, and a second window is exactly where it could bite.
  VkBool32 presentSupport = VK_FALSE;
  vkGetPhysicalDeviceSurfaceSupportKHR(
    dev_.physicalDevice(), dev_.graphicsQueueFamily(), surface_, &presentSupport);
  if (!presentSupport) {
    vkDestroySurfaceKHR(dev_.instance(), surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
    throw std::runtime_error(
      "RenderWindow: graphics queue family cannot present to this surface");
  }

  int fbW = 0, fbH = 0;
  glfwGetFramebufferSize(window_, &fbW, &fbH);
  extent_ = {static_cast<uint32_t>(fbW < 1 ? 1 : fbW),
             static_cast<uint32_t>(fbH < 1 ? 1 : fbH)};

  createSwapchain(); // may adjust extent_ to the surface's idea of the size
  createSizedResources();
  createCommandBuffer();
  createSyncObjects();
  createPresentSyncObjects();
  initTrace();

  dev_.registerWindow(this);
}

RenderWindow::RenderWindow(RenderDevice &device, uint32_t width,
                           uint32_t height, uint32_t ownerId)
  : dev_{device}
  , quads_{device}
  , blur_{device}
  , windowed_{false}
  , ownerId_{ownerId}
{
  auto lease = dev_.leaseGraphicsQueue();
  queue_ = lease.queue;
  queueMutex_ = lease.mutex;
  // Both grow buffers mid-frame, and both must wait on this window's frames
  // rather than the device's — see `QuadRenderer::ensureBufferCapacity`.
  quads_.setOwner(this);
  blur_.setOwner(this);
  extent_ = {width < 1 ? 1 : width, height < 1 ? 1 : height};
  logical_ = extent_;

  createSizedResources();
  createCommandBuffer();
  createSyncObjects();
  initTrace();

  dev_.registerWindow(this);
}

RenderWindow::~RenderWindow()
{
  TextureManager::getInstance().removeWindowTextureReferences(this);
  dev_.unregisterWindow(this);

  // A fence nobody collected. Closing it is only tidiness — the work it names
  // is waited for below, device-wide.
  if (frameFence_ >= 0) {
    close(frameFence_);
    frameFence_ = -1;
  }

  const VkDevice dev = dev_.getDevice();
  if (dev == VK_NULL_HANDLE) return;

  // A device-wide idle, not this window's fences.
  //
  // `waitForAllFrames()` waits on the frame fences, which signal when a
  // *submission* completes. The last present is not covered by them: it waits
  // on `renderFinishedSemaphores_` and hands the image to the presentation
  // engine, which is still using both the semaphore and the swapchain image
  // when the fence goes green. Destroying either there is what the validation
  // layer reports as VUID-vkDestroySemaphore-semaphore-05149 and
  // VUID-vkDestroySwapchainKHR-swapchain-01282 — and closing one window of
  // several is exactly when it happens, because the app carries on rather than
  // exiting straight afterwards.
  //
  // Device-wide rather than queue-wide because a sibling window may have work
  // queued against the same queue right now. This is rare and slow and both of
  // those are fine: a window closes once.
  dev_.waitDeviceIdle();

  // Its query pool, before the device's idle is forgotten.
  gpuTrace_.destroy();

  // Renderers first: their vertex buffers and blur targets are this window's,
  // and the attachments below are what they were drawing into.
  if (renderersReady_) {
    blur_.cleanUp();
    quads_.cleanUp();
    renderersReady_ = false;
  }

  for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
    if (imageAvailableSemaphores_[i] != VK_NULL_HANDLE) {
      vkDestroySemaphore(dev, imageAvailableSemaphores_[i], nullptr);
      imageAvailableSemaphores_[i] = VK_NULL_HANDLE;
    }
    if (readerSemaphores_[i] != VK_NULL_HANDLE) {
      vkDestroySemaphore(dev, readerSemaphores_[i], nullptr);
      readerSemaphores_[i] = VK_NULL_HANDLE;
    }
    if (inFlightFences_[i] != VK_NULL_HANDLE) {
      vkDestroyFence(dev, inFlightFences_[i], nullptr);
      inFlightFences_[i] = VK_NULL_HANDLE;
    }
  }
  if (commandBuffers_[0] != VK_NULL_HANDLE) {
    vkFreeCommandBuffers(dev, commandPool_, kMaxFramesInFlight,
                         commandBuffers_);
    for (auto &cb : commandBuffers_) cb = VK_NULL_HANDLE;
  }
  if (commandPool_ != VK_NULL_HANDLE) {
    vkDestroyCommandPool(dev, commandPool_, nullptr);
    commandPool_ = VK_NULL_HANDLE;
  }

  destroySizedResources();
  cleanupSwapchain();

  if (surface_ != VK_NULL_HANDLE) {
    vkDestroySurfaceKHR(dev_.instance(), surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
  }
}

void RenderWindow::createWindowSurface()
{
  VR(glfwCreateWindowSurface(dev_.instance(), window_, nullptr, &surface_),
     "failed to create window surface");
}

/// Everything whose size is the window's size. Split out because `resize()`
/// and the destructor both need exactly this set, and the two drifting apart
/// is how a resize leaks an attachment.
void RenderWindow::createSizedResources()
{
  // New attachments hold nothing of the last frame.
  partialBaseline_ = false;
  // The frame's own image — what the single-sampled main pass draws into —
  // unless the frame lands in the exported buffer, which is then that image.
  // Nothing multisampled and no depth here any more: those are a 3D scene's,
  // made on demand (`ensureSpatialTargets`).
  if (!directToExport()) createResolveResources();
  // The staging buffer is allocated on demand: only a readback needs it, and
  // most windows never have one. See `ensureStagingBuffer`.
  createFramebuffer();
}

void RenderWindow::destroySizedResources()
{
  const VkDevice dev = dev_.getDevice();

  if (framebuffer_ != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(dev, framebuffer_, nullptr);
    framebuffer_ = VK_NULL_HANDLE;
  }
  if (framebufferContinue_ != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(dev, framebufferContinue_, nullptr);
    framebufferContinue_ = VK_NULL_HANDLE;
  }

  if (stagingBufferMapped_) {
    if (stagingBufferAlloc_ != VK_NULL_HANDLE) dev_.unmapBuffer(stagingBufferAlloc_);
    stagingBufferMapped_ = nullptr;
  }
  dev_.destroyBuffer(stagingBuffer_, stagingBufferAlloc_);

  if (colorImageView_ != VK_NULL_HANDLE) {
    vkDestroyImageView(dev, colorImageView_, nullptr);
    colorImageView_ = VK_NULL_HANDLE;
  }
  dev_.destroyImage(colorImage_, colorImageAlloc_);

  destroyResolveResources();

  if (depthImageView_ != VK_NULL_HANDLE) {
    vkDestroyImageView(dev, depthImageView_, nullptr);
    depthImageView_ = VK_NULL_HANDLE;
  }
  dev_.destroyImage(depthImage_, depthImageAlloc_);

  // The 3D scene's targets, made again by the next frame that needs them.
  if (spatialFramebuffer_ != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(dev, spatialFramebuffer_, nullptr);
    spatialFramebuffer_ = VK_NULL_HANDLE;
  }
  if (spatialResolveView_ != VK_NULL_HANDLE) {
    vkDestroyImageView(dev, spatialResolveView_, nullptr);
    spatialResolveView_ = VK_NULL_HANDLE;
  }
  dev_.destroyImage(spatialResolveImage_, spatialResolveAlloc_);
}

void RenderWindow::createSwapchain()
{
  VkSurfaceCapabilitiesKHR caps {};
  vkGetPhysicalDeviceSurfaceCapabilitiesKHR(dev_.physicalDevice(), surface_, &caps);

  uint32_t formatCount = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(dev_.physicalDevice(), surface_, &formatCount, nullptr);
  std::vector<VkSurfaceFormatKHR> formats(formatCount);
  vkGetPhysicalDeviceSurfaceFormatsKHR(
    dev_.physicalDevice(), surface_, &formatCount, formats.data());

  VkSurfaceFormatKHR chosen = formats[0];
  for (const auto &f : formats) {
    // UNORM to match `colorFormat_`: the frame reaches this image through a
    // `vkCmdBlitImage`, and blit converts between formats. An sRGB
    // destination would take the already-encoded resolve as linear and encode
    // it a second time, washing out the whole window in windowed mode only.
    if (f.format == VK_FORMAT_B8G8R8A8_UNORM &&
        f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
      chosen = f;
      break;
    }
  }
  swapchainImageFormat_ = chosen.format;

  if (caps.currentExtent.width != UINT32_MAX) {
    swapchainExtent_ = caps.currentExtent;
  } else {
    int fbW = 0, fbH = 0;
    glfwGetFramebufferSize(window_, &fbW, &fbH);
    swapchainExtent_.width = std::clamp(
      static_cast<uint32_t>(fbW), caps.minImageExtent.width, caps.maxImageExtent.width);
    swapchainExtent_.height = std::clamp(
      static_cast<uint32_t>(fbH), caps.minImageExtent.height, caps.maxImageExtent.height);
  }

  // Keep offscreen target size in sync with the window framebuffer.
  extent_ = swapchainExtent_;
  logical_ = extent_;
  scale_ = 1.f;
#if defined(__APPLE__)
  // On a Retina screen the framebuffer is twice the window in each direction.
  // Layout and the pointer are in the window's units, as a compositor's client
  // has them on a scaled output — see `resizeTo`.
  int winW = 0, winH = 0;
  glfwGetWindowSize(window_, &winW, &winH);
  if (winW > 0 && winH > 0) {
    logical_ = {static_cast<uint32_t>(winW), static_cast<uint32_t>(winH)};
    scale_ = static_cast<float>(extent_.width) / static_cast<float>(winW);
  }
#endif

  uint32_t imageCount = caps.minImageCount + 1;
  if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount) {
    imageCount = caps.maxImageCount;
  }

  uint32_t presentModeCount = 0;
  vkGetPhysicalDeviceSurfacePresentModesKHR(
    dev_.physicalDevice(), surface_, &presentModeCount, nullptr);
  std::vector<VkPresentModeKHR> presentModes(presentModeCount);
  vkGetPhysicalDeviceSurfacePresentModesKHR(
    dev_.physicalDevice(), surface_, &presentModeCount, presentModes.data());

  // MAILBOX preferred, FIFO as the fallback.
  //
  // The history is worth keeping, because two of these were tried in anger:
  //
  //   FIFO      classic vsync, the only mode the spec guarantees. Correct and
  //             non-tearing, but presenting blocks until the next refresh, and
  //             that latency is felt directly in pointer work — dragging a
  //             boundary in TraceLoom (button down + move) visibly trailed the
  //             cursor. That is what drove us off it.
  //   IMMEDIATE no blocking and no queue, so the lowest latency available, at
  //             the cost of tearing. Ran this for a while; no tearing was
  //             actually observed, but it is a real risk we were simply
  //             getting away with.
  //   MAILBOX   non-tearing like FIFO, but present replaces the queued image
  //             instead of blocking, so a drag does not acquire FIFO's lag.
  //             Best of both, and where we settled.
  //
  // Only FIFO is guaranteed by the spec, and asking for a mode the surface did
  // not report is a validation error (VUID-VkSwapchainCreateInfoKHR-
  // presentMode-01281), not a silent downgrade — so this picks from what was
  // actually queried rather than naming a constant and hoping. That is what
  // makes the code portable to a driver without MAILBOX (MoltenVK being the
  // obvious question mark) without anyone having to know in advance.
  //
  // LAVA_PRESENT_MODE=fifo|mailbox|immediate forces one, for measuring the
  // latency trade above without a rebuild. An unsupported request still falls
  // back rather than crashing.
  auto hasMode = [&presentModes](VkPresentModeKHR m) {
    return std::find(presentModes.begin(), presentModes.end(), m) != presentModes.end();
  };

  // FIFO is the guaranteed floor; each branch below is an upgrade on it,
  // preferred in order.
  VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
  const char *presentName = "FIFO";
  if (hasMode(VK_PRESENT_MODE_MAILBOX_KHR)) {
    presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
    presentName = "MAILBOX";
  }
#ifdef VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
  else if (dev_.fifoLatestReadyEnabled() && hasMode(VK_PRESENT_MODE_FIFO_LATEST_READY_KHR)) {
    // Same guarantee as MAILBOX, different spelling.
    presentMode = VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
    presentName = "FIFO_LATEST_READY";
  }
#endif
  else if (hasMode(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
    // Ranked above plain FIFO deliberately. FIFO's blocking present is the
    // lag that drove this app off it for pointer work, and IMMEDIATE ran for
    // a long stretch here without tearing being observed. A surface offering
    // neither MAILBOX nor latest-ready leaves this as the only low-latency
    // option, and latency is the property this UI cares about most.
    presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    presentName = "IMMEDIATE";
  }

  if (const char *forced = std::getenv("LAVA_PRESENT_MODE")) {
    const std::string want(forced);
    VkPresentModeKHR requested = presentMode;
    const char *requestedName = nullptr;
    if (want == "fifo") {
      requested = VK_PRESENT_MODE_FIFO_KHR;
      requestedName = "FIFO";
    } else if (want == "mailbox") {
      requested = VK_PRESENT_MODE_MAILBOX_KHR;
      requestedName = "MAILBOX";
    } else if (want == "immediate") {
      requested = VK_PRESENT_MODE_IMMEDIATE_KHR;
      requestedName = "IMMEDIATE";
    }
#ifdef VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
    else if (want == "latest") {
      requested = VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
      requestedName = "FIFO_LATEST_READY";
    }
#endif
    if (requestedName != nullptr) {
#ifdef VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
      if (requested == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR
          && !dev_.fifoLatestReadyEnabled()) {
        std::cout << "Present mode FIFO_LATEST_READY needs "
                  << VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
                  << ", which this device does not expose; using " << presentName << "\n";
      } else
#endif
      if (hasMode(requested)) {
        presentMode = requested;
        presentName = requestedName;
      } else {
        std::cout << "Present mode " << requestedName
                  << " not supported by this surface; using " << presentName << "\n";
      }
    }
  }

  // MAILBOX needs a spare image to swap in, or it degrades to FIFO's pacing
  // with none of the latency benefit that is the whole reason for choosing it.
  if (presentMode == VK_PRESENT_MODE_MAILBOX_KHR && imageCount < 3) {
    imageCount = 3;
    if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount) {
      imageCount = caps.maxImageCount;
    }
  }

  VkSwapchainCreateInfoKHR sci {
    .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
    .surface = surface_,
    .minImageCount = imageCount,
    .imageFormat = swapchainImageFormat_,
    .imageColorSpace = chosen.colorSpace,
    .imageExtent = swapchainExtent_,
    .imageArrayLayers = 1,
    .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
    .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
    .preTransform = caps.currentTransform,
    .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
    .presentMode = presentMode,
    .clipped = VK_TRUE,
    .oldSwapchain = VK_NULL_HANDLE,
  };

  VR(vkCreateSwapchainKHR(dev_.getDevice(), &sci, nullptr, &swapchain_),
     "failed to create swapchain");

  uint32_t actualCount = 0;
  vkGetSwapchainImagesKHR(dev_.getDevice(), swapchain_, &actualCount, nullptr);
  swapchainImages_.resize(actualCount);
  vkGetSwapchainImagesKHR(dev_.getDevice(), swapchain_, &actualCount, swapchainImages_.data());

  swapchainImageViews_.resize(actualCount);
  for (uint32_t i = 0; i < actualCount; ++i) {
    swapchainImageViews_[i] = dev_.createImageView(
      swapchainImages_[i], swapchainImageFormat_, VK_IMAGE_ASPECT_COLOR_BIT, 1);
  }

  // One present-wait semaphore per swapchain image. Index by acquired image
  // index so a semaphore is only reused after that image is re-acquired
  // (which means the previous present that waited on it has finished).
  VkSemaphoreCreateInfo semInfo {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  renderFinishedSemaphores_.assign(actualCount, VK_NULL_HANDLE);
  for (uint32_t i = 0; i < actualCount; ++i) {
    VR(vkCreateSemaphore(dev_.getDevice(), &semInfo, nullptr, &renderFinishedSemaphores_[i]),
       "renderFinished semaphore");
  }

  std::cout << "Swapchain: " << swapchainExtent_.width << "x"
            << swapchainExtent_.height << " (" << actualCount
            << " images, present=" << presentName
            << ", framesInFlight=" << kMaxFramesInFlight << ")\n";
}

void RenderWindow::cleanupSwapchain()
{
  for (auto sem : renderFinishedSemaphores_) {
    if (sem != VK_NULL_HANDLE) vkDestroySemaphore(dev_.getDevice(), sem, nullptr);
  }
  renderFinishedSemaphores_.clear();

  for (auto view : swapchainImageViews_) {
    if (view != VK_NULL_HANDLE) vkDestroyImageView(dev_.getDevice(), view, nullptr);
  }
  swapchainImageViews_.clear();
  swapchainImages_.clear();
  if (swapchain_ != VK_NULL_HANDLE) {
    vkDestroySwapchainKHR(dev_.getDevice(), swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
  }
}

void RenderWindow::ensureSpatialTargets()
{
  if (spatialFramebuffer_ != VK_NULL_HANDLE) return;
  // Window-sized, so a scene's triangles keep their window coordinates and
  // the pass draws only its rect (the render area); made on the first frame
  // that draws 3D, so a window that never does owns none of it. A resize
  // drops them with everything else sized to the window.
  const VkSampleCountFlagBits samples = dev_.spatialSamples();
  const bool resolve = samples != VK_SAMPLE_COUNT_1_BIT;
  dev_.createImage(extent_.width, extent_.height, 1, samples, dev_.colorFormat(),
                   VK_IMAGE_TILING_OPTIMAL,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                     (resolve ? 0u : VK_IMAGE_USAGE_SAMPLED_BIT),
                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, colorImage_, colorImageAlloc_,
                   canvas::GpuTag{canvas::GpuCategory::WindowColor, ownerId_,
                                  "3D scene, multisampled"});
  colorImageView_ = dev_.createImageView(colorImage_, dev_.colorFormat(),
                                         VK_IMAGE_ASPECT_COLOR_BIT, 1);
  const VkFormat depthFormat = dev_.findDepthFormat();
  dev_.createImage(extent_.width, extent_.height, 1, samples, depthFormat,
                   VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, depthImage_, depthImageAlloc_,
                   canvas::GpuTag{canvas::GpuCategory::WindowDepth, ownerId_,
                                  "3D scene depth"});
  depthImageView_ = dev_.createImageView(depthImage_, depthFormat,
                                         VK_IMAGE_ASPECT_DEPTH_BIT, 1);
  std::vector<VkImageView> attachments{colorImageView_, depthImageView_};
  if (resolve) {
    dev_.createImage(extent_.width, extent_.height, 1, VK_SAMPLE_COUNT_1_BIT,
                     dev_.colorFormat(), VK_IMAGE_TILING_OPTIMAL,
                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, spatialResolveImage_,
                     spatialResolveAlloc_,
                     canvas::GpuTag{canvas::GpuCategory::WindowResolve, ownerId_,
                                    "3D scene, resolved for compositing"});
    spatialResolveView_ = dev_.createImageView(spatialResolveImage_, dev_.colorFormat(),
                                               VK_IMAGE_ASPECT_COLOR_BIT, 1);
    attachments.push_back(spatialResolveView_);
  }
  VkFramebufferCreateInfo info{
    .sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
    .renderPass      = dev_.spatialRenderPass(),
    .attachmentCount = static_cast<uint32_t>(attachments.size()),
    .pAttachments    = attachments.data(),
    .width           = extent_.width,
    .height          = extent_.height,
    .layers          = 1,
  };
  VR(vkCreateFramebuffer(dev_.getDevice(), &info, nullptr, &spatialFramebuffer_),
     "failed to create the 3D scene framebuffer!");
}

VkImageView RenderWindow::spatialResultView() const
{
  return spatialResolveView_ != VK_NULL_HANDLE ? spatialResolveView_ : colorImageView_;
}

void RenderWindow::beginSpatialPass(VkCommandBuffer commandBuffer, const Boundary &b)
{
  // The scene's rect, from layout to framebuffer pixels, outward.
  const float sx = static_cast<float>(extent_.width) / static_cast<float>(logical_.width);
  const float sy = static_cast<float>(extent_.height) / static_cast<float>(logical_.height);
  const int32_t x0 = std::max(0, static_cast<int32_t>(std::floor(b.x * sx)));
  const int32_t y0 = std::max(0, static_cast<int32_t>(std::floor(b.y * sy)));
  const int32_t x1 = std::min(static_cast<int32_t>(extent_.width),
                              static_cast<int32_t>(std::ceil((b.x + b.w) * sx)));
  const int32_t y1 = std::min(static_cast<int32_t>(extent_.height),
                              static_cast<int32_t>(std::ceil((b.y + b.h) * sy)));
  std::array<VkClearValue, 2> clearValues{};
  clearValues[0].color = {{0.f, 0.f, 0.f, 0.f}};
  clearValues[1].depthStencil = {1.0f, 0};
  VkRenderPassBeginInfo info{
    .sType           = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass      = dev_.spatialRenderPass(),
    .framebuffer     = spatialFramebuffer_,
    .renderArea      = {{x0, y0},
                        {static_cast<uint32_t>(std::max(0, x1 - x0)),
                         static_cast<uint32_t>(std::max(0, y1 - y0))}},
    .clearValueCount = static_cast<uint32_t>(clearValues.size()),
    .pClearValues    = clearValues.data(),
  };
  vkCmdBeginRenderPass(commandBuffer, &info, VK_SUBPASS_CONTENTS_INLINE);
}

void RenderWindow::createResolveResources()
{
  // The frame: what the single-sampled main pass draws into, when it is not
  // drawing into the exported buffer. TRANSFER_SRC for the present blit, a
  // readback and a blur capture; TRANSFER_DST for compositing a blurred
  // region back under glass panels.
  dev_.createImage(extent_.width,
              extent_.height,
              1,
              VK_SAMPLE_COUNT_1_BIT,
              dev_.colorFormat(),
              VK_IMAGE_TILING_OPTIMAL,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT,
              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
              resolveImage_,
              resolveImageAlloc_,
              canvas::GpuTag{canvas::GpuCategory::WindowResolve, ownerId_,
                             "what the frame resolves into"},
              // Only for a host that samples it: a second view, of the sRGB
              // format, needs the image to allow one, and that can cost the
              // driver's compression on every other window.
              sampledTarget_ ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0);

  resolveImageView_ = dev_.createImageView(
    resolveImage_, dev_.colorFormat(), VK_IMAGE_ASPECT_COLOR_BIT, 1);
  if (sampledTarget_) {
    sampledView_ = dev_.createImageView(
      resolveImage_, VK_FORMAT_R8G8B8A8_SRGB, VK_IMAGE_ASPECT_COLOR_BIT, 1);
  }
}

void RenderWindow::destroyResolveResources()
{
  for (VkImageView *view : {&resolveImageView_, &sampledView_}) {
    if (*view == VK_NULL_HANDLE) continue;
    vkDestroyImageView(dev_.getDevice(), *view, nullptr);
    *view = VK_NULL_HANDLE;
  }
  dev_.destroyImage(resolveImage_, resolveImageAlloc_);
}

void RenderWindow::setSampledTarget(bool sampled)
{
  if (sampled == sampledTarget_) return;
  sampledTarget_ = sampled;
  // The constructor made the image without the second view.
  waitForAllFrames();
  destroyResolveResources();
  syncResolveTarget();
}

void RenderWindow::ensureStagingBuffer()
{
  const VkDeviceSize needed =
    static_cast<VkDeviceSize>(extent_.width) * extent_.height * 4;
  if (stagingBuffer_ != VK_NULL_HANDLE && stagingBufferSize_ >= needed) return;
  if (stagingBuffer_ != VK_NULL_HANDLE) {
    // A resize left one that is too small. It may still be the source of a
    // capture the GPU has not finished with.
    waitForAllFrames();
    if (stagingBufferMapped_ != nullptr) {
      dev_.unmapBuffer(stagingBufferAlloc_);
      stagingBufferMapped_ = nullptr;
    }
    dev_.destroyBuffer(stagingBuffer_, stagingBufferAlloc_);
  }
  createStagingBuffer();
}

void RenderWindow::createStagingBuffer()
{
  stagingBufferSize_ =
    static_cast<VkDeviceSize>(extent_.width) * extent_.height * 4;

  dev_.createBuffer(stagingBufferSize_,
               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               stagingBuffer_,
               stagingBufferAlloc_,
               canvas::GpuTag{canvas::GpuCategory::WindowStaging, ownerId_,
                              "host copy for readPixels"});

  stagingBufferMapped_ = dev_.mapBuffer(stagingBufferAlloc_);
  if (!stagingBufferMapped_) {
    throw std::runtime_error("failed to map staging buffer memory!");
  }
}

bool RenderWindow::exportIsRenderable() const
{
  return exportTarget_ != nullptr && exportTarget_->renderable();
}

VkImage RenderWindow::frameImage() const
{
  return directToExport() ? exportTarget_->image() : resolveImage_;
}

VkImageView RenderWindow::frameImageView() const
{
  return directToExport() ? exportTarget_->view() : resolveImageView_;
}

void RenderWindow::syncResolveTarget()
{
  // The frame is about to land somewhere else; whatever is there was not
  // drawn by the last frame. (The blurred frame that switches it is drawn
  // whole anyway — this is for the frame after.)
  partialBaseline_ = false;
  const bool direct = directToExport();
  if (direct && resolveImage_ != VK_NULL_HANDLE) {
    destroyResolveResources();
  } else if (!direct && resolveImage_ == VK_NULL_HANDLE) {
    createResolveResources();
  }
  rebuildFramebuffer();
}

void RenderWindow::rebuildFramebuffer()
{
  const VkDevice dev = dev_.getDevice();
  if (framebuffer_ != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(dev, framebuffer_, nullptr);
    framebuffer_ = VK_NULL_HANDLE;
  }
  if (framebufferContinue_ != VK_NULL_HANDLE) {
    vkDestroyFramebuffer(dev, framebufferContinue_, nullptr);
    framebufferContinue_ = VK_NULL_HANDLE;
  }
  createFramebuffer();
}

void RenderWindow::createFramebuffer()
{
  // One attachment: the frame itself. The main pass is single-sampled and has
  // no depth — see `RenderDevice::createRenderPass`.
  VkImageView attachments[] = {frameImageView()};

  // The attachment may be *larger* than the framebuffer: an exported
  // buffer is allocated in steps so a resize can reuse it, and the frame
  // occupies its top-left corner. A framebuffer smaller than its attachments
  // is legal and is what makes the corner the render area — the same
  // rectangle the consumer crops to, and the same one the blit used to write.
  auto makeFb = [&](VkRenderPass rp, VkFramebuffer *out) {
    VkFramebufferCreateInfo framebufferInfo {
      .sType           = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass      = rp,
      .attachmentCount = 1,
      .pAttachments    = attachments,
      .width           = extent_.width,
      .height          = extent_.height,
      .layers          = 1,
    };
    VR(vkCreateFramebuffer(dev_.getDevice(), &framebufferInfo, nullptr, out),
       "failed to create framebuffer!");
  };
  makeFb(dev_.getRenderPass(), &framebuffer_);
  makeFb(dev_.renderPassContinue(), &framebufferContinue_);
}

void RenderWindow::createCommandBuffer()
{
  VkCommandPoolCreateInfo poolInfo {
    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
    .queueFamilyIndex = dev_.graphicsQueueFamily(),
  };
  VR(vkCreateCommandPool(dev_.getDevice(), &poolInfo, nullptr, &commandPool_),
     "failed to create window command pool!");
  VkCommandBufferAllocateInfo allocInfo {
    .sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool        = commandPool_,
    .level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = kMaxFramesInFlight,
  };
  VR(vkAllocateCommandBuffers(dev_.getDevice(), &allocInfo, commandBuffers_),
     "failed to allocate command buffers!");
}

void RenderWindow::initTrace()
{
#ifdef TRACY_ENABLE
  const std::string name = (windowed_ ? "Window " : "Surface ") + std::to_string(ownerId_);
  gpuTrace_.create(dev_, queue_, *queueMutex_, commandPool_, "GPU " + name);
  damagePlotName_ = "Changed tiles % (" + name + ")";
#endif
}

void RenderWindow::createSyncObjects()
{
  VkFenceCreateInfo fenceInfo {
    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    .flags = VK_FENCE_CREATE_SIGNALED_BIT,  // first use of each slot is free
  };
  for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
    VR(vkCreateFence(dev_.getDevice(), &fenceInfo, nullptr, &inFlightFences_[i]),
       "vkCreateFence failed.");
  }
  currentFrame_ = 0;
}

void RenderWindow::createPresentSyncObjects()
{
  // Acquire semaphores are per frames-in-flight (safe: tied to the frame fence).
  // Present-wait (renderFinished) semaphores live with the swapchain images —
  // see createSwapchain / cleanupSwapchain.
  VkSemaphoreCreateInfo semInfo {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
    VR(vkCreateSemaphore(dev_.getDevice(), &semInfo, nullptr, &imageAvailableSemaphores_[i]),
       "imageAvailable semaphore");
  }
}

void RenderWindow::beginMainRenderPass(VkCommandBuffer commandBuffer, bool clear,
                                       const VkRect2D *area)
{
  if (!clear) {
    // Every pass leaves the frame in TRANSFER_SRC — a blur capture, a 3D
    // scene, the last frame's blit or readback — and the continue pass loads
    // it as a colour attachment. The colour writes before that are ordered by
    // the pass's own dependency into TRANSFER, which this chains from.
    VkImageMemoryBarrier toColor{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = frameImage(),
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    // Both source stages, since the resolve was read by the capture blit
    // (TRANSFER) and SHADER_READ is in the access mask.
    vkCmdPipelineBarrier(
      commandBuffer,
      VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
      1, &toColor);
  }

  std::array<VkClearValue, 1> clearValues {};
  // Alpha 0 for a surface someone else composites; see `setTransparent`.
  clearValues[0].color = {{0.0f, 0.0f, 0.0f, transparent_ ? 0.0f : 1.0f}};

  VkRenderPassBeginInfo renderPassInfo {
    .sType           = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
    .renderPass      = clear ? dev_.getRenderPass() : dev_.renderPassContinue(),
    .framebuffer     = clear ? framebuffer_ : framebufferContinue_,
    .renderArea      = area != nullptr ? *area : VkRect2D{.offset = {0, 0}, .extent = extent_},
    .clearValueCount = static_cast<uint32_t>(clearValues.size()),
    .pClearValues    = clearValues.data(),
  };

  vkCmdBeginRenderPass(
    commandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);

  VkViewport viewport {
    .x        = 0.0f,
    .y        = 0.0f,
    .width    = static_cast<float>(extent_.width),
    .height   = static_cast<float>(extent_.height),
    .minDepth = 0.0f,
    .maxDepth = 1.0f,
  };

  vkCmdSetViewport(commandBuffer, 0, 1, &viewport);

  VkRect2D scissor {
    .offset = {0, 0},
    .extent = extent_,
  };

  vkCmdSetScissor(commandBuffer, 0, 1, &scissor);
}

void RenderWindow::endMainRenderPass(VkCommandBuffer commandBuffer)
{
  vkCmdEndRenderPass(commandBuffer);
}

void RenderWindow::waitForInFlightFrame()
{
  if (inFlightFences_[currentFrame_] == VK_NULL_HANDLE) return;
  // Time spent here is the GPU (or the presentation engine) being behind.
  ZoneScopedN("Wait for frame slot");
  vkWaitForFences(dev_.getDevice(), 1, &inFlightFences_[currentFrame_], VK_TRUE,
                  UINT64_MAX);
}

void RenderWindow::waitForAllFrames()
{
  // Gather non-null fences (init order may leave some unset during teardown).
  VkFence fences[kMaxFramesInFlight];
  uint32_t n = 0;
  for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
    if (inFlightFences_[i] != VK_NULL_HANDLE) {
      fences[n++] = inFlightFences_[i];
    }
  }
  if (n == 0) return;
  vkWaitForFences(dev_.getDevice(), n, fences, VK_TRUE, UINT64_MAX);
}

uint64_t RenderWindow::oldestUnretiredSubmission() const
{
  uint64_t oldest = UINT64_MAX;
  for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
    if (slotSubmission_[i] == 0) continue;  // slot never submitted
    if (inFlightFences_[i] == VK_NULL_HANDLE) continue;
    // Signalled means that submission has completed and nothing it referenced
    // is live any more.
    if (vkGetFenceStatus(dev_.getDevice(), inFlightFences_[i]) == VK_SUCCESS) {
      continue;
    }
    if (slotSubmission_[i] < oldest) oldest = slotSubmission_[i];
  }
  return oldest;
}

void RenderWindow::submitFrame(
  std::function<void(VkCommandBuffer, u32)> mainCallback)
{
  // Wait only for *this* slot. The other slot may still be on the GPU — that
  // is the whole point of frames-in-flight. Application should already have
  // waited this slot before rewriting its host-visible buffers.
  //
  // Fence is reset only after we know we will submit: an early return with a
  // reset fence leaves the slot stuck unsignalled forever.
  waitForInFlightFrame();

  // Until this frame is submitted, nothing promises the attachments hold the
  // last frame drawn: a stale swapchain returns below without drawing, and a
  // failure throws. Either way the next frame has to be drawn whole.
  partialBaseline_ = false;

  const uint32_t frame = currentFrame_;
  VkCommandBuffer cmd = commandBuffers_[frame];
  VkFence fence = inFlightFences_[frame];

  uint32_t swapImageIndex = 0;
  if (windowed_) {
    ZoneScopedN("Acquire swapchain image");
    VkResult acq = vkAcquireNextImageKHR(
      dev_.getDevice(), swapchain_, UINT64_MAX, imageAvailableSemaphores_[frame],
      VK_NULL_HANDLE, &swapImageIndex);
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
      // Swapchain is stale; ensureFramebufferSize() rebuilds it. Fence stays
      // signalled so the next attempt on this slot is free.
      return;
    }
    if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
      VR(acq, "vkAcquireNextImageKHR failed");
    }
  }

  vkResetFences(dev_.getDevice(), 1, &fence);

  const u32 imageIndex = 0; // offscreen framebuffer index (single target)

  vkResetCommandBuffer(cmd, 0);

  VkCommandBufferBeginInfo beginInfo {
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO
  };

  VR(vkBeginCommandBuffer(cmd, &beginInfo),
     "failed to begin recording command buffer!");
  // Last frame's timestamps from this slot, read back and reset outside any
  // render pass — the one place in the buffer that is.
  gpuTrace_.collect(cmd);

  {
  CANVAS_GPU_ZONE(gpuTrace_, cmd, "Frame");

  // Taken back from the consumer before anything writes it, because the render
  // pass is about to resolve into it. Contents discarded when the frame covers
  // the whole render area; kept when it is a partial redraw, which resolves
  // only the damaged rectangles over the frame already in the buffer.
  if (directToExport()) {
    if (partialFrame_) exportTarget_->recordAcquireForRead(cmd);
    else exportTarget_->recordAcquireForRendering(cmd);
  }
  // The same for a picture the host samples: the last frame left it readable by
  // shaders, and a partial redraw goes on from it as every other pass does,
  // from TRANSFER_SRC.
  if (sampledTarget_ && partialFrame_) {
    VkImageMemoryBarrier back{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = resolveImage_,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &back);
  }

  // Main UI — callback owns begin/end of main pass(es) for blur interrupts.
  mainCallback(cmd, imageIndex);

  if (windowed_) {
    // Blit offscreen resolve → swapchain image, then present.
    VkImage swapImage = swapchainImages_[swapImageIndex];

    VkImageMemoryBarrier toDst {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = swapImage,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    // From the stage the acquire semaphore is waited at, not TOP_OF_PIPE: the
    // presentation engine may still be reading this image until the semaphore
    // signals, and only a barrier that starts from the waited stage is
    // ordered after it.
    vkCmdPipelineBarrier(
      cmd,
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      0, 0, nullptr, 0, nullptr, 1, &toDst);

    VkImageBlit blit {
      .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .srcOffsets = {{0, 0, 0},
                     {static_cast<int32_t>(extent_.width),
                      static_cast<int32_t>(extent_.height), 1}},
      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .dstOffsets = {{0, 0, 0},
                     {static_cast<int32_t>(swapchainExtent_.width),
                      static_cast<int32_t>(swapchainExtent_.height), 1}},
    };
    vkCmdBlitImage(
      cmd,
      resolveImage_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      swapImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      1, &blit, VK_FILTER_LINEAR);

    VkImageMemoryBarrier toPresent {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = 0,
      .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = swapImage,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    vkCmdPipelineBarrier(
      cmd,
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
      0, 0, nullptr, 0, nullptr, 1, &toPresent);
  } else if (directToExport()) {
    // Exported buffers are step-allocated (`Application::exportCapacity`), so
    // the image is usually larger than `extent_` and the slack past the right
    // and bottom edges holds uninitialized VRAM or a recycled window's pixels.
    // Whenever the consumer upscales this buffer with linear filtering (e.g. a
    // scale-1 frost plate or shadow tile on a HiDPI output, or a fractional
    // scale rounding up by a pixel), the last output texel samples past
    // `extent_ - 0.5` and blends in texel `extent_`, showing a 1-pixel line of
    // stale pixels along the cropped edge. Replicating the last column and row
    // by one pixel restores `CLAMP_TO_EDGE` behaviour at the crop boundary.
    const bool padRight =
      extent_.width > 0 && extent_.width < exportTarget_->width();
    const bool padBottom =
      extent_.height > 0 && extent_.height < exportTarget_->height();
    const bool needGuard =
      (padRight || padBottom) && !(partialFrame_ && partialRects_.empty());
    if (needGuard) {
      VkImage img = exportTarget_->image();
      VkImageMemoryBarrier toGeneral {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask =
          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      };
      vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
          VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
        &toGeneral);

      const VkImageSubresourceLayers sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      const int32_t w = static_cast<int32_t>(extent_.width);
      const int32_t h = static_cast<int32_t>(extent_.height);
      VkImageCopy copies[3];
      uint32_t copyCount = 0;
      if (padRight) {
        copies[copyCount++] = {
          .srcSubresource = sub,
          .srcOffset = {w - 1, 0, 0},
          .dstSubresource = sub,
          .dstOffset = {w, 0, 0},
          .extent = {1, extent_.height, 1},
        };
      }
      if (padBottom) {
        copies[copyCount++] = {
          .srcSubresource = sub,
          .srcOffset = {0, h - 1, 0},
          .dstSubresource = sub,
          .dstOffset = {0, h, 0},
          .extent = {extent_.width, 1, 1},
        };
      }
      if (padRight && padBottom) {
        copies[copyCount++] = {
          .srcSubresource = sub,
          .srcOffset = {w - 1, h - 1, 0},
          .dstSubresource = sub,
          .dstOffset = {w, h, 0},
          .extent = {1, 1, 1},
        };
      }
      vkCmdCopyImage(cmd, img, VK_IMAGE_LAYOUT_GENERAL, img,
                     VK_IMAGE_LAYOUT_GENERAL, copyCount, copies);
      exportTarget_->recordRelease(cmd, dev_.graphicsQueueFamily(),
                                   VK_IMAGE_LAYOUT_GENERAL);
    } else {
      // Nothing to copy: the render pass resolved into the shared image, and
      // its final layout already left it in TRANSFER_SRC. All that is left is
      // to say it is not ours any more — GENERAL, and over to the foreign
      // queue.
      exportTarget_->recordRelease(cmd, dev_.graphicsQueueFamily(),
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }
  } else if (exportTarget_ != nullptr) {
    // Export the long way round: blit resolve → the shared image, then hand it
    // over. For a buffer that cannot be a colour attachment — see
    // `DmabufImage::renderable`.
    //
    // Same shape as the swapchain path above, and for the same reason — the
    // resolve is the frame, and everything after it is a destination. The
    // difference is only in what "handed over" means: a swapchain image goes
    // to PRESENT_SRC and stays ours, this one goes to GENERAL and stops being
    // ours at all.
    exportTarget_->recordAcquire(cmd);

    // Into the corner, at 1:1, rather than across the whole image: the target
    // is at least this window's size and usually larger, because it is
    // allocated in steps so that a resize can reuse it. Blitting to its full
    // extent would scale the frame up into the slack; the consumer crops the
    // slack away instead, and what it crops to is exactly this rectangle.
    // Replicate the 1-pixel right and bottom edges into the slack so linear
    // upscaling at the consumer's crop boundary clamps to the edge instead of
    // sampling stale or uninitialized pixels past `extent_`.
    const int32_t w = static_cast<int32_t>(extent_.width);
    const int32_t h = static_cast<int32_t>(extent_.height);
    const bool padRight =
      extent_.width > 0 && extent_.width < exportTarget_->width();
    const bool padBottom =
      extent_.height > 0 && extent_.height < exportTarget_->height();
    const VkImageSubresourceLayers sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    VkImageBlit blits[4];
    uint32_t blitCount = 0;
    blits[blitCount++] = {
      .srcSubresource = sub,
      .srcOffsets = {{0, 0, 0}, {w, h, 1}},
      .dstSubresource = sub,
      .dstOffsets = {{0, 0, 0}, {w, h, 1}},
    };
    if (padRight) {
      blits[blitCount++] = {
        .srcSubresource = sub,
        .srcOffsets = {{w - 1, 0, 0}, {w, h, 1}},
        .dstSubresource = sub,
        .dstOffsets = {{w, 0, 0}, {w + 1, h, 1}},
      };
    }
    if (padBottom) {
      blits[blitCount++] = {
        .srcSubresource = sub,
        .srcOffsets = {{0, h - 1, 0}, {w, h, 1}},
        .dstSubresource = sub,
        .dstOffsets = {{0, h, 0}, {w, h + 1, 1}},
      };
    }
    if (padRight && padBottom) {
      blits[blitCount++] = {
        .srcSubresource = sub,
        .srcOffsets = {{w - 1, h - 1, 0}, {w, h, 1}},
        .dstSubresource = sub,
        .dstOffsets = {{w, h, 0}, {w + 1, h + 1, 1}},
      };
    }
    vkCmdBlitImage(cmd,
                   resolveImage_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   exportTarget_->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   blitCount, blits, VK_FILTER_NEAREST);

    exportTarget_->recordRelease(cmd, dev_.graphicsQueueFamily());
  } else if (sampledTarget_) {
    // Offscreen GPU-sampled target (e.g. 3D HMI screen): transition the
    // resolved image straight to SHADER_READ_ONLY_OPTIMAL for the host 3D pass.
    VkImageMemoryBarrier toSampled{
      .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask       = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask       = VK_ACCESS_SHADER_READ_BIT,
      .oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image               = resolveImage_,
      .subresourceRange =
        {
          .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
          .baseMipLevel   = 0,
          .levelCount     = 1,
          .baseArrayLayer = 0,
          .layerCount     = 1,
        },
    };
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &toSampled);
  } else if (stagingBuffer_ != VK_NULL_HANDLE) {
    // Offscreen: copy resolve → staging for readPixels().
    VkBufferImageCopy copyRegion {
      .bufferOffset      = 0,
      .bufferRowLength    = 0,
      .bufferImageHeight = 0,
      .imageSubresource =
        {
          .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
          .mipLevel       = 0,
          .baseArrayLayer = 0,
          .layerCount     = 1,
        },
      .imageOffset = {0, 0, 0},
      .imageExtent = {extent_.width, extent_.height, 1},
    };

    vkCmdCopyImageToBuffer(cmd,
                          resolveImage_,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          stagingBuffer_,
                          1,
                          &copyRegion);
  }
  } // GPU zone "Frame"

  VR(vkEndCommandBuffer(cmd), "failed to record command buffer!");

  VkSubmitInfo submitInfo {
    .sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = 1,
    .pCommandBuffers    = &cmd,
  };

  VkSemaphore waits[2];
  VkPipelineStageFlags waitStages[2];
  uint32_t waitCount = 0;
  // Present-wait semaphore is keyed by swapchain image index, not frame slot.
  VkSemaphore renderFinished = VK_NULL_HANDLE;
  if (windowed_) {
    assert(swapImageIndex < renderFinishedSemaphores_.size());
    renderFinished = renderFinishedSemaphores_[swapImageIndex];
    waits[waitCount] = imageAvailableSemaphores_[frame];
    waitStages[waitCount++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &renderFinished;
  }
  // The consumer may still be compositing the last frame out of the buffer
  // this one writes. Only the writes into it wait: a resolve is a colour
  // attachment write, a blur frame's copy is a transfer, and everything before
  // either still runs.
  if (VkSemaphore readers = waitForReaders(frame); readers != VK_NULL_HANDLE) {
    waits[waitCount] = readers;
    waitStages[waitCount++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_TRANSFER_BIT;
  }
  submitInfo.waitSemaphoreCount = waitCount;
  submitInfo.pWaitSemaphores = waits;
  submitInfo.pWaitDstStageMask = waitStages;

  // The handover fence, if this device can produce one. Signalled by the same
  // submit that writes the shared image, exported just below and attached to
  // the buffer so a consumer waits for exactly this work.
  VkSemaphore handover = exportTarget_ ? exportTarget_->handoverSemaphore()
                                       : VK_NULL_HANDLE;
  if (handover != VK_NULL_HANDLE) {
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &handover;
  }

  // Index already claimed at the top of `render()`, before a single command
  // was recorded. See there for why the ordering matters.

  {
    ZoneScopedN("Queue submit and present");
    std::lock_guard queueLock(*queueMutex_);
    VR(vkQueueSubmit(queue_, 1, &submitInfo, fence),
       "failed to submit draw command buffer!");
    // The frame is on its way to every attachment it names, so the next one
    // may start from it. See `partialBaseline_`.
    partialBaseline_ = true;

    if (windowed_) {
    VkPresentInfoKHR presentInfo {
      .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
      .waitSemaphoreCount = 1,
      .pWaitSemaphores = &renderFinished,
      .swapchainCount = 1,
      .pSwapchains = &swapchain_,
      .pImageIndices = &swapImageIndex,
    };
    VkResult pr = vkQueuePresentKHR(queue_, &presentInfo);
    if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR &&
        pr != VK_ERROR_OUT_OF_DATE_KHR) {
      VR(pr, "vkQueuePresentKHR failed");
    }
    }
  }
  bool fenced = false;
  if (handover != VK_NULL_HANDLE) {
    // Exported while the submit is still pending, which is the point: the
    // sync_file becomes signalled when the work does, and the export resets
    // the semaphore so the next frame can signal it again.
    //
    // The old fd goes first: a consumer that never collected the last one has
    // said by not asking that it does not want it.
    if (frameFence_ >= 0) close(frameFence_);
    frameFence_ = exportTarget_->publishFence();
    fenced = frameFence_ >= 0;
  }

  if (!windowed_) {
    // Offscreen readback needs the staging copy finished — this window's copy,
    // in this window's command buffer, signalling this window's fence. A
    // `vkDeviceWaitIdle` here would be both broader than needed and illegal:
    // it requires external synchronization of *every* queue on the device, and
    // a sibling window is submitting on another one right now.
    //
    // Exporting waits for a different reason, and the difference is who is
    // told. Hanging the fence off the buffer costs nothing and is right for a
    // consumer that honours implicit synchronisation — but it only helps if
    // the consumer looks, and NVIDIA never has; it is why Wayland grew an
    // explicit-sync protocol at all. Measured: trusting that fence alone reads
    // the surface before it is written about one run in five.
    //
    // So the wait is skipped only where the consumer has *said* it takes the
    // fence and waits on it — `setExportFenceHonoured`, answered by whoever
    // owns the buffers, and collected through `takeFrameFence`. Then the frame
    // ends here with the work merely queued: this wait was ~4 ms of every
    // client frame, taken on the compositor's event loop, where it delayed
    // every other client's frame and every input event behind it.
    //
    // Everything else waits, and a readback most of all — it needs the pixels,
    // not a promise.
    if (!fenced || exportTarget_ == nullptr || !dev_.exportFenceHonoured()) {
      // `LAVA_FRAME_PROBE` reports what that costs, because "the handover is
      // fenced" is a claim about startup and this is the frame-by-frame truth:
      // a device that cannot export a fence, or a consumer that does not take
      // one, lands here every frame and nothing else says so.
      static const bool probe = std::getenv("LAVA_FRAME_PROBE") != nullptr;
      if (!probe || exportTarget_ == nullptr) {
        waitForAllFrames();
      } else {
        const auto before = std::chrono::steady_clock::now();
        waitForAllFrames();
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - before).count();
        static uint64_t count = 0, total = 0, worst = 0;
        static auto reported = std::chrono::steady_clock::now();
        ++count;
        total += static_cast<uint64_t>(us);
        worst = std::max(worst, static_cast<uint64_t>(us));
        const auto now = std::chrono::steady_clock::now();
        if (now - reported > std::chrono::seconds(2)) {
          reported = now;
          std::cerr << "canvas: export wait " << count << " frames, mean "
                    << double(total) / double(count) / 1000.0 << " ms, max "
                    << double(worst) / 1000.0 << " ms\n";
          count = total = worst = 0;
        }
      }
    }
  }

  // Next record/submit uses the other slot (CPU can overlap with this GPU work).
  currentFrame_ = (currentFrame_ + 1) % kMaxFramesInFlight;
  ++frameCounter_;

  // Garbage collection used to happen here. It reads every window's fences,
  // which is a question only answerable between frames — see
  // `Application::retireFrames`.

  // Presented content changed — any prior capture cache is stale.
  invalidateCaptureCache();
}

void RenderWindow::readPixels(uint8_t *dst, size_t dstSize)
{
  // Nothing has ever been copied out of this window, so there is nothing to
  // hand back. Reachable now that the buffer is allocated on demand: an
  // exported window blits its frame into a dma-buf and records no readback at
  // all, so asking it for pixels was already answering with a stale frame.
  if (stagingBufferMapped_ == nullptr) return;
  size_t n = std::min(dstSize, static_cast<size_t>(stagingBufferSize_));
  memcpy(dst, stagingBufferMapped_, n);
}

VkSemaphore RenderWindow::waitForReaders(uint32_t frame)
{
  if (!exportTarget_ || !dev_.canImportSyncFd()) return VK_NULL_HANDLE;
  const int fence = exportTarget_->exportReaderFences();
  if (fence < 0) return VK_NULL_HANDLE;

  VkSemaphore &semaphore = readerSemaphores_[frame];
  if (semaphore == VK_NULL_HANDLE) {
    VkSemaphoreCreateInfo info {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (vkCreateSemaphore(dev_.getDevice(), &info, nullptr, &semaphore) !=
        VK_SUCCESS) {
      semaphore = VK_NULL_HANDLE;
      close(fence);
      return VK_NULL_HANDLE;
    }
  }
  // Temporary: the payload is consumed by the one wait and the semaphore goes
  // back to unsignalled, ready for this slot's next frame. Legal because the
  // slot's fence was waited on before this frame was recorded, so no pending
  // submit still names the semaphore. A successful import takes the fd.
  VkImportSemaphoreFdInfoKHR import {
    .sType      = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
    .semaphore  = semaphore,
    .flags      = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
    .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
    .fd         = fence,
  };
  if (dev_.importSemaphoreFd()(dev_.getDevice(), &import) != VK_SUCCESS) {
    close(fence);
    return VK_NULL_HANDLE;
  }
  return semaphore;
}

void RenderWindow::captureFrame(uint8_t *dst, size_t dstSize)
{
  const VkImage source = frameImage();
  assert(source != VK_NULL_HANDLE);

  // Main pass finalLayout leaves resolve as TRANSFER_SRC (also the present blit source).
  waitForAllFrames();

  // The first capture of this window's life is what pays for the readback
  // buffer, and on a compositor most windows never take one.
  ensureStagingBuffer();
  if (stagingBufferMapped_ == nullptr) return;

  VkCommandBuffer cmd = dev_.beginSingleTimeCommands();

  // A frame that was resolved into the shared buffer belongs to the consumer
  // now, so reading it is a real acquisition — the one place the *contents*
  // have to survive the round trip, which is why it is not the discarding
  // acquire the frame path uses. Handed straight back below.
  if (directToExport()) exportTarget_->recordAcquireForRead(cmd);

  VkBufferImageCopy copyRegion{
    .bufferOffset = 0,
    .bufferRowLength = 0,
    .bufferImageHeight = 0,
    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
    .imageOffset = {0, 0, 0},
    .imageExtent = {extent_.width, extent_.height, 1},
  };
  vkCmdCopyImageToBuffer(cmd, source,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuffer_, 1,
                         &copyRegion);

  if (directToExport()) {
    exportTarget_->recordRelease(cmd, dev_.graphicsQueueFamily(),
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  }

  VkBufferMemoryBarrier bufBarrier{
    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .buffer = stagingBuffer_,
    .offset = 0,
    .size = VK_WHOLE_SIZE,
  };
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                       &bufBarrier, 0, nullptr);

  dev_.endSingleTimeCommands(cmd);
  readPixels(dst, dstSize);

  // Refresh shared cache for subsequent region crops.
  const size_t need =
    static_cast<size_t>(extent_.width) * extent_.height * 4;
  if (dstSize >= need) {
    captureCache_.assign(dst, dst + need);
    captureCacheW_ = extent_.width;
    captureCacheH_ = extent_.height;
    captureCacheValid_ = true;
  } else {
    captureCacheValid_ = false;
  }
}

bool RenderWindow::capturePng(std::vector<uint8_t> &outPng, int x, int y, int w, int h,
                        int maxSide, int *outW, int *outH)
{
  const int fullW = static_cast<int>(extent_.width);
  const int fullH = static_cast<int>(extent_.height);
  if (fullW < 1 || fullH < 1) return false;

  // A region is asked for in layout pixels — it is a node's frame, usually —
  // and cut from the framebuffer, so it comes back at full resolution.
  if (scale_ != 1.f && w > 0 && h > 0) {
    const int x1 = static_cast<int>(std::ceil((x + w) * scale_));
    const int y1 = static_cast<int>(std::ceil((y + h) * scale_));
    x = static_cast<int>(std::floor(x * scale_));
    y = static_cast<int>(std::floor(y * scale_));
    w = x1 - x;
    h = y1 - y;
  }

  if (w <= 0 || h <= 0) {
    x = 0;
    y = 0;
    w = fullW;
    h = fullH;
  }

  // Clamp to framebuffer.
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x >= fullW || y >= fullH) return false;
  w = std::min(w, fullW - x);
  h = std::min(h, fullH - y);
  if (w < 1 || h < 1) return false;

  // One GPU readback per settled frame; further crops are pure CPU.
  if (!captureCacheValid_ || captureCacheW_ != extent_.width ||
      captureCacheH_ != extent_.height ||
      captureCache_.size() !=
        static_cast<size_t>(fullW) * static_cast<size_t>(fullH) * 4) {
    captureCache_.resize(static_cast<size_t>(fullW) * static_cast<size_t>(fullH) *
                         4);
    captureFrame(captureCache_.data(), captureCache_.size());
  }

  std::vector<uint8_t> region(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  for (int row = 0; row < h; ++row) {
    const uint8_t *src =
      captureCache_.data() + (static_cast<size_t>(y + row) * fullW + x) * 4;
    uint8_t *dst = region.data() + static_cast<size_t>(row) * w * 4;
    std::memcpy(dst, src, static_cast<size_t>(w) * 4);
  }

  int encW = 0;
  int encH = 0;
  if (!canvas::encodeRgbaPng(region.data(), w, h, w * 4, maxSide, outPng, encW,
                             encH)) {
    return false;
  }
  if (outW) *outW = encW;
  if (outH) *outH = encH;
  return true;
}

bool RenderWindow::windowShouldClose() const
{
  return window_ && glfwWindowShouldClose(window_);
}

void RenderWindow::requestClose()
{
  if (window_) glfwSetWindowShouldClose(window_, GLFW_TRUE);
}

void RenderWindow::setWindowFrame(int x, int y, int width, int height)
{
  if (!windowed_ || !window_) return;
  if (width < 1) width = 1;
  if (height < 1) height = 1;

  glfwSetWindowPos(window_, x, y);

  int curW = 0, curH = 0;
  glfwGetWindowSize(window_, &curW, &curH);
  if (curW != width || curH != height) {
    glfwSetWindowSize(window_, width, height);
  }
  // Framebuffer size may lag a frame; resize() in the render loop rebuilds
  // swapchain/targets when it changes.
}

void RenderWindow::setWindowVisible(bool visible)
{
  if (!windowed_ || !window_) return;
  if (visible) {
    glfwShowWindow(window_);
  } else {
    glfwHideWindow(window_);
  }
}

bool RenderWindow::resize()
{
  if (!windowed_ || !window_) return false;

  int fbW = 0, fbH = 0;
  glfwGetFramebufferSize(window_, &fbW, &fbH);
  if (fbW < 1 || fbH < 1) return false;

  if (static_cast<uint32_t>(fbW) == extent_.width &&
      static_cast<uint32_t>(fbH) == extent_.height &&
      static_cast<uint32_t>(fbW) == swapchainExtent_.width &&
      static_cast<uint32_t>(fbH) == swapchainExtent_.height) {
    return false;
  }

  // Only this window's work has to drain, but there is no cheap way to wait
  // for one window's submissions without also naming the shared resources its
  // command buffers reference, so this stays a device-wide idle. A resize is
  // rare and already janky; a second window blocking for a moment is not the
  // cost worth optimising here.
  dev_.waitDeviceIdle();

  // Render passes and pipelines survive — nothing about them is sized.
  destroySizedResources();
  cleanupSwapchain();

  extent_ = {static_cast<uint32_t>(fbW), static_cast<uint32_t>(fbH)};

  createSwapchain(); // sets the layout size with it
  createSizedResources();

  std::cout << "Framebuffer resized to " << extent_.width << "x"
            << extent_.height << '\n';
  return true;
}

bool RenderWindow::resizeTo(uint32_t width, uint32_t height, float scale)
{
  if (windowed_) return false;
  if (width < 1 || height < 1) return false;
  if (!(scale > 0.f)) scale = 1.f;
  // Rounded, not ceiled: the scene shows the buffer at the layout size, so a
  // framebuffer a pixel too big is resampled by the compositor — the blur
  // this is here to get rid of — while one rounded to the nearest pixel is
  // off by under half of one.
  const uint32_t deviceW = std::max<uint32_t>(
    1, static_cast<uint32_t>(std::lround(static_cast<double>(width) * scale)));
  const uint32_t deviceH = std::max<uint32_t>(
    1, static_cast<uint32_t>(std::lround(static_cast<double>(height) * scale)));
  if (width == logical_.width && height == logical_.height &&
      deviceW == extent_.width && deviceH == extent_.height) {
    return false;
  }
  logical_ = {width, height};
  scale_ = scale;
  width = deviceW;
  height = deviceH;
  if (width == extent_.width && height == extent_.height) {
    // Only the layout size moved (a scale change that rounds to the same
    // framebuffer): nothing sized to the extent has to be rebuilt, but the
    // tile grid damage is counted on has.
    damage_.invalidate();
    return true;
  }

  // This window's own frames, not the device's. Only these attachments are
  // being rebuilt, and they are named by nobody else's command buffers — so
  // unlike the windowed path above there is no reason to idle the whole
  // device and stall every other surface.
  waitForAllFrames();

  // A target too small for the new extent is dropped: recording a frame
  // against it between here and the caller's `setExportTarget` would draw
  // outside an image of the previous dimensions. One that still fits is kept,
  // which is the common case — exported buffers are stepped so a resize
  // usually reuses the one it has — and keeping it is what stops every step of
  // a drag from allocating a resolve image the window is about to give back.
  if (exportTarget_ != nullptr && (exportTarget_->width() < width ||
                                   exportTarget_->height() < height)) {
    exportTarget_ = nullptr;
  }

  destroySizedResources();
  extent_ = {width, height};
  createSizedResources();
  return true;
}

// ─── Renderers ─────────────────────────────────────────────────────────────

void RenderWindow::initRenderers()
{
  if (renderersReady_) return;

  // Ordered 2D renderer: replays the draw list in index order across its quad
  // and line-strip pipelines, so paint order is emission order rather than the
  // old lines < geometry < text z-split.
  quads_.init();
  blur_.init();
  // Needs BlurPass's scene render pass, hence after its init rather than
  // inside quads_.init().
  quads_.createSceneTargetPipeline(blur_.sceneRenderPass());

  renderersReady_ = true;
}

void RenderWindow::setExportTarget(canvas::DmabufImage *target)
{
  if (windowed_) {
    throw std::runtime_error(
      "setExportTarget: a window that presents already has a destination");
  }
  if (target != nullptr &&
      (target->width() < extent_.width || target->height() < extent_.height)) {
    // Larger is allowed and is the normal case — exported buffers are
    // allocated in steps so that a resize can keep the one it has, and the
    // frame lands in the corner of it (see the blit in `submitFrame`, and the
    // source box the consumer crops with). Smaller is not: the frame would be
    // silently clipped, with no error anywhere.
    throw std::runtime_error("setExportTarget: target is smaller than this window");
  }
  if (target == exportTarget_) return;
  // Anything still running was recorded against the old destination.
  waitForAllFrames();
  exportTarget_ = target;
  // A new buffer holds none of what the last frame drew.
  damage_.invalidate();
  partialBaseline_ = false;
  // Which image the frame lands in has just changed, and with it whether this
  // window owns one at all.
  syncResolveTarget();
}

bool RenderWindow::takeDamage(std::vector<canvas::DamageRect> &out)
{
  // The escape hatch, and the A/B: every frame damaged whole, as before.
  static const bool fullDamage = [] {
    const char *v = std::getenv("LAVA_FULL_DAMAGE");
    return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
  }();
  if (windowed_ || exportTarget_ == nullptr || fullDamage) {
    out.clear();
    damage_.take(out);  // still drain it, so turning the hatch on is clean
    out.clear();
    return false;
  }
  if (!damage_.take(out)) return false;
  if (scale_ != 1.f) {
    // The consumer damages the buffer, so the tiles go out in its pixels —
    // outward, so a scaled edge never leaves half a pixel stale.
    const float sx = static_cast<float>(extent_.width) / logical_.width;
    const float sy = static_cast<float>(extent_.height) / logical_.height;
    for (auto &r : out) {
      const int x0 = static_cast<int>(std::floor(r.x * sx));
      const int y0 = static_cast<int>(std::floor(r.y * sy));
      const int x1 = std::min(static_cast<int>(extent_.width),
                              static_cast<int>(std::ceil((r.x + r.width) * sx)));
      const int y1 = std::min(static_cast<int>(extent_.height),
                              static_cast<int>(std::ceil((r.y + r.height) * sy)));
      r.x = x0;
      r.y = y0;
      r.width = std::max(0, x1 - x0);
      r.height = std::max(0, y1 - y0);
    }
  }
  return true;
}

int RenderWindow::takeFrameFence()
{
  const int fd = frameFence_;
  frameFence_ = -1;
  return fd;
}

void RenderWindow::setGlyphAtlas(VkImageView view, VkSampler sampler)
{
  quads_.setAtlas(view, sampler);
}

void RenderWindow::setViewTransform(float zoom, float panX, float panY)
{
  quads_.setViewTransform(zoom > 0.f ? zoom : 1.f, panX, panY);
}

void RenderWindow::pushBlurComposite(float x, float y, float w, float h,
                                     float viewW, float viewH, float radius,
                                     float cornerRadius,
                                     QuadRenderer::Glass glass, float adapt,
                                     float saturation)
{
  if (w <= 0.f || h <= 0.f || viewW <= 0.f || viewH <= 0.f) return;
  const vec2 uv = blur_.uvScaleFor(radius);
  quads_.pushBlurResultImage(
    {x, y}, {w, h},
    {x / viewW * uv.x, y / viewH * uv.y},
    {(x + w) / viewW * uv.x, (y + h) / viewH * uv.y}, cornerRadius,
    0xffffffffu, glass, adapt, radius <= 0.f && sharpGlass_, saturation);
}

namespace {

/// Resolves a command's `(param, w)` side-buffer range against the array it
/// indexes. False means the command is malformed and must be dropped.
///
/// Deliberately paranoid about two things that cannot happen while the
/// producer is LavaUI in this process, and become reachable the moment a draw
/// list is authored somewhere the renderer does not control:
///
///   - `first + count` evaluated in 32 bits wraps, so a large `first` with a
///     small `count` passes a plain `first + count > size` test and then
///     indexes far outside the array. Compared in 64 bits here.
///   - `w` is a float. Converting one that is negative, NaN, or larger than
///     `UINT32_MAX` to an unsigned integer is undefined behaviour, not a big
///     number — so the value is range-checked *before* the cast. NaN fails
///     every comparison, which is exactly the answer wanted.
///
/// Uniform across every side-buffer command on purpose: "is this range
/// valid" should have one answer and one implementation, not a slightly
/// different hand-rolled test per case.
bool sideBufferRange(const canvas::DrawCommand &cmd, size_t available,
                     uint32_t minCount, uint32_t &first, uint32_t &count)
{
  if (!(cmd.w >= static_cast<float>(minCount))) return false;
  if (!(cmd.w <= static_cast<float>(UINT32_MAX))) return false;
  first = cmd.param;
  count = static_cast<uint32_t>(cmd.w);
  return static_cast<uint64_t>(first) + count <= available;
}

/// Symmetric cubic ease, the default a timed transition gets.
///
/// Linear motion is the one curve that always looks mechanical, and easing
/// only the end looks like a stumble. This accelerates and decelerates by the
/// same amount, which is what makes a group of nodes moving different
/// distances over the same duration read as one gesture.
float easeInOutCubic(float t)
{
  t = std::clamp(t, 0.f, 1.f);
  if (t < 0.5f) return 4.f * t * t * t;
  const float f = -2.f * t + 2.f;
  return 1.f - (f * f * f) * 0.5f;
}

/// A texture id carried in a float field, with the same cast guard.
/// Returns 0 — never a valid id — for anything out of range.
uint32_t textureIdFromFloat(float v)
{
  if (!(v >= 1.f) || !(v <= static_cast<float>(UINT32_MAX))) return 0;
  return static_cast<uint32_t>(v);
}

} // namespace

void RenderWindow::replayDrawList(const canvas::DrawList &list, float viewW,
                                  float viewH,
                                  std::vector<Boundary> &outBoundaries)
{
  ZoneScopedN("Replay draw list");
  outBoundaries.clear();
  // This frame's blinking rects say when the next flip is; none says there
  // is no blink at all. See `blinkRect` and `finishBlink`.
  blinkSeenThisFrame_ = false;
  blinkNextFlipThisFrame_ = -1.0;
  // Cleared per replay, not carried: a claim is about the frame that made it,
  // and a producer that stops sending one is saying it is no longer opaque.
  opaqueX_ = opaqueY_ = opaqueW_ = opaqueH_ = 0.f;
  sampledLiveSurface_ = false;
  // Pin the complete submitted working set before resolving any view. This is
  // per window: another window may advance its cache while this one simply
  // replays the retained frame it already owns.
  std::unordered_set<uint32_t> textureIds;
  for (size_t i = 0; i < list.commandCount; ++i) {
    const auto &command = list.commands[i];
    const auto kind = static_cast<canvas::DrawCommandKind>(command.kind);
    if (kind == canvas::DrawCommandKind::image && command.param != 0)
      textureIds.insert(command.param);
    else if (kind == canvas::DrawCommandKind::imageSurface && command.param != 0) {
      sampledLiveSurface_ = true;
      const uint32_t maxSide =
        command.aux > 0.f ? static_cast<uint32_t>(command.aux) : 0u;
      if (const int id = TextureManager::getInstance().resolveSurfaceTexture(
            command.param, maxSide);
          id > 0) {
        textureIds.insert(static_cast<uint32_t>(id));
      }
    } else if (kind == canvas::DrawCommandKind::spatialTriangles) {
      if (command.y == 1.f) {
        sampledLiveSurface_ = true;
        const uint32_t surfaceId = textureIdFromFloat(command.x);
        const uint32_t maxSide =
          command.aux > 0.f ? static_cast<uint32_t>(command.aux) : 0u;
        if (const int id = TextureManager::getInstance().resolveSurfaceTexture(
              surfaceId, maxSide);
            id > 0) {
          textureIds.insert(static_cast<uint32_t>(id));
        }
      } else if (const uint32_t id = textureIdFromFloat(command.x)) {
        textureIds.insert(id);
      }
    }
  }
  TextureManager::getInstance().updateWindowTextureReferences(this, textureIds);
  // Rect + radius of each open content-blur scope, so End knows what region
  // to composite. A stack even though the draw list forbids nesting today,
  // because an unbalanced End must not pop something that was never pushed.
  std::vector<canvas::DrawCommand> contentScopes;

  // ─── Scene nodes ─────────────────────────────────────────────────────────
  //
  // `ox`/`oy` is the accumulated offset of the open nodes: every position
  // below is emitted through it. Applying the transform *here*, as vertices
  // are built, is what keeps the shared-memory promise intact — the
  // alternative, rewriting the command and glyph arrays into a translated
  // copy, would mean the renderer copying every frame it was handed
  // precisely so it would not have to.
  struct OpenNode {
    uint32_t id       = 0;
    float    x = 0.f, y = 0.f, w = 0.f, h = 0.f;  // absolute viewport
    float    parentOx = 0.f, parentOy = 0.f;
    float    parentOpacity = 1.f;
    uint32_t flags     = 0;
    /// Where the hover and press tints sit inside the box. See `BeginNode`.
    float    hoverInsetX = 0.f, hoverInsetY = 0.f;
    size_t   recordIndex = 0;
    bool     clipped   = false;
    /// The scissor in force *inside* this node, so children inherit it.
    float    clipX0 = -1e9f, clipY0 = -1e9f, clipX1 = 1e9f, clipY1 = 1e9f;
  };
  std::vector<OpenNode> openNodes;
  ++sceneReplayIndex_;
  float                 ox = 0.f;
  float                 oy = 0.f;
  // Multiplied down the tree, so a faded parent fades its children with it
  // rather than each having to know what its ancestors are doing.
  float                 opacity = 1.f;
  sceneNodes_.clear();

  // Every colour the subtree emits goes through this. Same reasoning as the
  // offset: applied as vertices are built rather than by rewriting the
  // producer's arrays, so nothing is copied.
  const auto faded = [&opacity](uint32_t color) {
    return opacity >= 1.f ? color : withScaledAlpha(color, opacity);
  };

  // A `Glass` prefix waiting for the command it belongs to. Taken by the next
  // fill, image or backdrop and cleared there, so it can never leak onto a
  // later quad — see `DrawCommandKind::glass`.
  QuadRenderer::Glass pendingGlass;
  // An `ImageClip` waiting for its image: the rounded box's half size and
  // radius, or a zero half size for none. Taken by the next image.
  vec2 pendingClipHalf{0.f, 0.f};
  float pendingClipRadius = 0.f;
  const auto takeGlass = [&pendingGlass] {
    const QuadRenderer::Glass glass = pendingGlass;
    pendingGlass = {};
    return glass;
  };
  // Runs one push with the pending glass set, and clears it after.
  const auto withGlass = [&](auto &&push) {
    quads_.setGlass(takeGlass());
    push();
    quads_.setGlass({});
  };

  // Must match the slot waitForInFlightFrame() just freed / submit will use.
  quads_.begin({viewW, viewH}, currentFrameSlot());

  // ─── 3D scenes ───────────────────────────────────────────────────────────
  //
  // Depth-tested triangles are drawn off the main pass, in a multisampled
  // one of their own, and composited back where they stood in the list.
  // A *run* is a stretch of `spatialTriangles` outside any content blur: it
  // opens at the first, becomes a segment of its own between two
  // `Spatial3D` boundaries, and closes before whatever comes next — the
  // composite is pushed there, so everything drawn after the scene in the
  // list is drawn over it, as it was in one pass. The rect is the scene's
  // (`spatialBegin`) within the scissor in force; a shadow or reflection
  // inside a `withSpatialBlur` is in a content blur and stays where it was.
  bool spatialRunOpen = false;
  float spatialSceneX = 0.f, spatialSceneY = 0.f;
  float spatialSceneW = -1.f, spatialSceneH = -1.f;  // < 0: no spatialBegin yet
  canvas::DrawCommand spatialRun{};
  const auto closeSpatialRun = [&] {
    if (!spatialRunOpen) return;
    spatialRunOpen = false;
    quads_.closeSegment();
    outBoundaries.push_back(
      {Boundary::Kind::Spatial3DEnd, 0.f, spatialRun.x, spatialRun.y,
       spatialRun.w, spatialRun.h});
    if (spatialTargetsReady()) {
      quads_.setGlass({});
      quads_.pushImage({spatialRun.x, spatialRun.y}, {spatialRun.w, spatialRun.h},
                       {spatialRun.x / viewW, spatialRun.y / viewH},
                       {(spatialRun.x + spatialRun.w) / viewW,
                        (spatialRun.y + spatialRun.h) / viewH},
                       0xffffffffu, spatialResultView());
    }
  };

  for (size_t cmdIndex = 0; cmdIndex < list.commandCount; ++cmdIndex) {
    const auto &cmd = list.commands[cmdIndex];
    if (spatialRunOpen &&
        static_cast<canvas::DrawCommandKind>(cmd.kind) !=
          canvas::DrawCommandKind::spatialTriangles) {
      closeSpatialRun();
    }
    switch (static_cast<canvas::DrawCommandKind>(cmd.kind)) {
    case canvas::DrawCommandKind::beginNode: {
      OpenNode node;
      node.id       = cmd.param;
      node.flags    = cmd.color;
      if (cmd.aux > 0.f) {
        const auto packed = static_cast<uint32_t>(cmd.aux);
        node.hoverInsetX = static_cast<float>(packed & 0x3ffu) * 0.25f;
        node.hoverInsetY = static_cast<float>(packed >> 10) * 0.25f;
      }
      sceneState_[node.id].hoverSnap =
        (node.flags & canvas::kSceneNodeHoverSnap) != 0;
      node.parentOx      = ox;
      node.parentOy      = oy;
      node.parentOpacity = opacity;
      // The node's own box sits at the parent's offset; only its *children*
      // are moved by the scroll, which is why the viewport is computed
      // before the scroll is applied.
      node.x = ox + cmd.x;
      node.y = oy + cmd.y;
      node.w = cmd.w;
      node.h = cmd.h;

      // The producer-declared animation moves the node itself, so it lands
      // before the viewport is recorded — a node animated across the screen
      // must be hit-tested where it is now, not where it started.
      if (const auto anim = sceneState_.find(node.id);
          anim != sceneState_.end()) {
        anim->second.lastSeen = sceneReplayIndex_;
        if (anim->second.animationSeen) {
          node.x += anim->second.translateX;
          node.y += anim->second.translateY;
          opacity *= anim->second.opacity;
        }
      }

      if (node.flags & canvas::kSceneNodeAbsoluteCoordinates) {
        // LavaUI emits window-space primitives. Preserve only the transform
        // inherited from an enclosing retained node plus this node's declared
        // animation; adding node.x/y would double its layout position.
        ox = node.parentOx + node.x - (node.parentOx + cmd.x);
        oy = node.parentOy + node.y - (node.parentOy + cmd.y);
      } else {
        ox = node.x;
        oy = node.y;
      }
      // Seeded from what this node was last known to be, so a frame whose
      // `EndNode` never arrived leaves the extent alone instead of
      // collapsing it — see `SceneNodeState::contentH`.
      float contentW = node.w;
      float contentH = node.h;
      float emittedTop = 0.f;
      float emittedBottom = node.h;
      uint32_t hoverTint = 0;
      uint32_t pressTint = 0;
      if (const auto it = sceneState_.find(node.id); it != sceneState_.end()) {
        // Subtracted: scrolling down moves the content up.
        //
        // Rounded to whole pixels, because what is under this is drawn with a
        // linear sampler. An eased scroll passes through a different fraction
        // every frame, and a glyph placed at y + 0.5 spreads each row of its
        // ink over two rows of the frame at half strength — a 1px stroke (the
        // rules of a ▤ in a file list) pulsed from crisp to faint and back
        // with every frame of a wheel scroll, which read as blinking. A drag
        // of the thumb holds each position for a frame or more and hid it.
        // The state keeps full precision; only where it is drawn is snapped,
        // so the easing is still smooth at one pixel a step and hit testing is
        // off by half a pixel at most.
        ox -= std::round(it->second.scrollX);
        oy -= std::round(it->second.scrollY);
        if (it->second.extentKnown) {
          contentW      = it->second.contentW;
          contentH      = it->second.contentH;
          emittedTop    = it->second.emittedTop;
          emittedBottom = it->second.emittedBottom;
          hoverTint     = it->second.hoverTint;
          pressTint     = it->second.pressTint;
        }
      }

      // What the ancestors allow, before this node narrows it: a node is
      // hit-testable wherever its own rect is visible, and its own scissor
      // never trims that.
      if (!openNodes.empty()) {
        node.clipX0 = openNodes.back().clipX0;
        node.clipY0 = openNodes.back().clipY0;
        node.clipX1 = openNodes.back().clipX1;
        node.clipY1 = openNodes.back().clipY1;
      }
      const float inheritedX0 = node.clipX0;
      const float inheritedY0 = node.clipY0;
      const float inheritedX1 = node.clipX1;
      const float inheritedY1 = node.clipY1;

      if (node.flags & canvas::kSceneNodeClip) {
        const float below = canvas::sceneNodeClipOutsetBottom(node.flags);
        quads_.pushScissor({node.x, node.y}, {node.w, node.h + below});
        node.clipped = true;
        node.clipX0 = std::max(node.clipX0, node.x);
        node.clipY0 = std::max(node.clipY0, node.y);
        node.clipX1 = std::min(node.clipX1, node.x + node.w);
        node.clipY1 = std::min(node.clipY1, node.y + node.h + below);
      }

      node.recordIndex = sceneNodes_.size();
      canvas::SceneNodeRect record{node.id, node.x, node.y, node.w, node.h,
                                   contentW, contentH, emittedTop,
                                   emittedBottom, hoverTint, pressTint,
                                   node.flags};
      record.clipX0 = inheritedX0;
      record.clipY0 = inheritedY0;
      record.clipX1 = inheritedX1;
      record.clipY1 = inheritedY1;
      sceneNodes_.push_back(record);
      openNodes.push_back(node);
      break;
    }
    case canvas::DrawCommandKind::nodeAnimate: {
      if (openNodes.empty()) break;  // outside any node; nothing to animate
      auto      &anim  = sceneState_[openNodes.back().id];
      const bool first = !anim.animationSeen;

      bool retargeted = false;
      if (cmd.color & canvas::kSceneAnimOpacity) {
        const float target = std::clamp(cmd.w, 0.f, 1.f);
        retargeted |= target != anim.targetOpacity;
        anim.targetOpacity = target;
      }
      if (cmd.color & canvas::kSceneAnimTranslate) {
        retargeted |= cmd.x != anim.targetTranslateX;
        retargeted |= cmd.y != anim.targetTranslateY;
        anim.targetTranslateX = cmd.x;
        anim.targetTranslateY = cmd.y;
      }
      anim.animationTau   = cmd.aux > 0.f ? cmd.aux : 0.f;
      anim.animationTimed = (cmd.color & canvas::kSceneAnimDuration) != 0;
      anim.animationSeen  = true;

      if (first) {
        // Nothing to have moved from — see `NodeAnimate`. Applied here, not
        // on the next step, so this frame already draws it in place.
        anim.opacity    = anim.targetOpacity;
        anim.translateX = anim.targetTranslateX;
        anim.translateY = anim.targetTranslateY;
      } else if (retargeted) {
        // In flight until it arrives, which is what makes the arrival an
        // edge rather than a condition that stays true forever after.
        anim.animationRunning = true;
      }
      if (!first && retargeted && anim.animationTimed) {
        // The clock starts where the node actually is, not where the last
        // transition was aiming — retargeting mid-flight has to continue from
        // the visible position or it jumps.
        //
        // Stamped with the frame's own time rather than read from the clock
        // here, so every node retargeted in this replay shares one start.
        // That is the whole coordination guarantee: same start, same
        // duration, same landing, whatever the distances.
        anim.startOpacity    = anim.opacity;
        anim.startTranslateX = anim.translateX;
        anim.startTranslateY = anim.translateY;
        anim.animationStart  = sceneAnimationTime_;
      }
      break;
    }
    case canvas::DrawCommandKind::nodeScrollTo: {
      if (openNodes.empty() || cmd.param == 0) break;
      auto &state = sceneState_[openNodes.back().id];
      if (state.scrollRequestSerial == cmd.param) break;
      state.scrollRequestSerial = cmd.param;
      state.targetX = std::max(0.f, cmd.x);
      state.targetY = std::max(0.f, cmd.y);
      if (cmd.color & canvas::kSceneScrollImmediate) {
        // The running transform as well as the state. `BeginNode` baked
        // `ox`/`oy` a few commands ago out of the offset this request
        // supersedes, so setting only the state would draw this frame at the
        // old position and land the snap one frame late — which is exactly
        // the frame of lag the flag exists to remove.
        // Rounded both sides, as `BeginNode` applied it.
        ox += std::round(state.scrollX) - std::round(state.targetX);
        oy += std::round(state.scrollY) - std::round(state.targetY);
        state.scrollX      = state.targetX;
        state.scrollY      = state.targetY;
        state.scrollReport = true;
      }
      sceneResume_ = true;
      break;
    }
    case canvas::DrawCommandKind::endNode: {
      if (openNodes.empty()) break;  // unbalanced; ignore rather than corrupt
      const OpenNode node = openNodes.back();
      openNodes.pop_back();

      // Over the subtree, before our own scissor pops — the overlay is the
      // node's own rect so its own clip changes nothing, but an ancestor's
      // still has to apply.
      const uint32_t hoverTint = cmd.color;
      const uint32_t pressTint = cmd.param;
      if (hoverTint != 0 || pressTint != 0) {
        float hoverAmount = 0.f;
        float pressAmount = 0.f;
        if (const auto it = sceneState_.find(node.id);
            it != sceneState_.end()) {
          hoverAmount = it->second.hoverAmount;
          pressAmount = it->second.pressAmount;
        }
        // A cross-fade rather than a stack: the press tint *replaces* the
        // hover one, so hover recedes by exactly as much as press arrives.
        // Guarded on the press tint existing, because a node that declares
        // only a hover tint must not dim itself when pressed.
        const float pressK = pressTint != 0 ? pressAmount : 0.f;
        const float hoverK = hoverAmount * (1.f - pressK);
        // `aux` is the producer's corner radius. A hover chip on a
        // rounded row has to match the fill underneath or it reads as a
        // hard box leaking past the corners.
        const float radius = cmd.aux > 0.f ? cmd.aux : 0.f;
        // The chip, not the hit rect: a full-width row is clickable to its
        // edges and still lights up as the inset shape it selects with.
        const float tintW = std::max(0.f, node.w - 2.f * node.hoverInsetX);
        const float tintH = std::max(0.f, node.h - 2.f * node.hoverInsetY);
        const float tintX = node.x + node.hoverInsetX;
        const float tintY = node.y + node.hoverInsetY;
        if (hoverTint != 0 && hoverK > 0.f) {
          quads_.pushBox({tintX, tintY}, {tintW, tintH},
                         withScaledAlpha(hoverTint, hoverK), radius);
        }
        if (pressK > 0.f) {
          quads_.pushBox({tintX, tintY}, {tintW, tintH},
                         withScaledAlpha(pressTint, pressK), radius);
        }
      }

      if (node.clipped) quads_.popScissor();
      // Content extent arrives here because this is where the producer knows
      // it — see `endNode` in idl/drawlist.npidl. Recorded against the node's
      // identity, not just this frame, so the next frame can be short
      // without the scroll snapping back.
      auto &record    = sceneNodes_[node.recordIndex];
      record.contentW = cmd.x > 0.f ? cmd.x : node.w;
      record.contentH = cmd.y > 0.f ? cmd.y : node.h;
      // w/h zero means "I drew all of it", which is what a producer that
      // does not virtualize says by saying nothing.
      const bool partial = cmd.w > 0.f || cmd.h > 0.f;
      record.emittedTop    = partial ? cmd.w : 0.f;
      record.emittedBottom = partial ? cmd.h : record.contentH;
      auto &state     = sceneState_[node.id];
      state.contentW  = record.contentW;
      state.contentH  = record.contentH;
      state.emittedTop    = record.emittedTop;
      state.emittedBottom = record.emittedBottom;
      record.hoverTint    = hoverTint;
      record.pressTint    = pressTint;
      state.hoverTint     = hoverTint;
      state.pressTint     = pressTint;
      state.extentKnown = true;
      state.lastSeen    = sceneReplayIndex_;

      // The content may have got *shorter* than where this node is parked.
      //
      // Scroll position survives a change of content, deliberately — that is
      // what lets a virtualized list emit a short band per frame without
      // snapping to its top. But a node whose content is genuinely replaced by
      // less of it (one page of a settings panel swapped for a smaller one) is
      // then sitting past the end of everything there is, showing nothing, and
      // nothing will correct it: the wheel clamps on the way *in*, so a page
      // nobody scrolls again stays blank until they do.
      //
      // Clamped against the full extent rather than the emitted band, which is
      // short on purpose while a virtualized producer catches up. Only the
      // target moves; the step below carries `scrollY` to it and reports the
      // new position, so the producer's own idea of the offset — what its hit
      // testing and lazy mounting use — comes along the same way it always
      // does.
      const float travelY = std::max(0.f, state.contentH - node.h);
      const float travelX = std::max(0.f, state.contentW - node.w);
      if (state.targetY > travelY || state.targetX > travelX) {
        state.targetY = std::min(state.targetY, travelY);
        state.targetX = std::min(state.targetX, travelX);
        sceneResume_  = true;
      }

      // This publish may have extended how far the node can travel. It was
      // parked at the edge of the previous band with a target beyond it —
      // settled but not arrived — and nothing else will wake it, because
      // settling is precisely the promise not to ask for frames on its own.
      // Checked here rather than in the step, since the step for this frame
      // has already run against the *previous* span; the rows arrive now.
      if (state.targetY != state.scrollY) {
        const float limit =
          std::max(state.emittedTop, state.emittedBottom - node.h);
        const float reach =
          std::clamp(state.targetY, state.emittedTop, limit);
        // Half a pixel, the same threshold the step calls arrival, so a node
        // that cannot meaningfully move does not ask for a frame to prove it.
        if (std::abs(reach - state.scrollY) >= 0.5f) sceneResume_ = true;
      }
      ox                = node.parentOx;
      oy                = node.parentOy;
      opacity           = node.parentOpacity;
      break;
    }
    case canvas::DrawCommandKind::imageClip:
      pendingClipHalf = {std::max(0.f, cmd.w) * 0.5f, std::max(0.f, cmd.h) * 0.5f};
      pendingClipRadius = std::max(0.f, cmd.aux);
      break;
    case canvas::DrawCommandKind::glass:
      pendingGlass = {
        .refractPx = std::max(0.f, cmd.aux),
        .rim = static_cast<float>(std::min(cmd.param, 255u)) / 255.f,
        .cornerRadius = std::max(0.f, cmd.w),
        .frost = std::clamp(cmd.h, 0.f, 1.f),
        .magnify = std::clamp(cmd.x, 1.f, 4.f)};
      break;
    case canvas::DrawCommandKind::rect:
      withGlass([&] {
        quads_.pushBox({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h},
                       faded(cmd.color), 0.f);
      });
      break;
    case canvas::DrawCommandKind::roundedRect:
      withGlass([&] {
        quads_.pushBox({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h},
                       faded(cmd.color), cmd.aux);
      });
      break;
    case canvas::DrawCommandKind::blinkRect: {
      // Which half of its period the caret is in, by this renderer's clock.
      // A generation not drawn before restarts the blink, shown: the
      // producer bumps it on every edit and caret move, which is what holds
      // the caret solid while somebody types.
      const double now = blinkClock();
      const double period = cmd.aux > 0.f ? std::clamp(double(cmd.aux), 0.1, 60.0) : 1.0;
      const double half = period / 2.0;
      if (!blinkActive_ || cmd.param != blinkGeneration_) {
        blinkActive_ = true;
        blinkGeneration_ = cmd.param;
        blinkEpoch_ = now;
      }
      const double phase = std::floor((now - blinkEpoch_) / half);
      const double flip = blinkEpoch_ + (phase + 1.0) * half;
      if (blinkNextFlipThisFrame_ < 0 || flip < blinkNextFlipThisFrame_) {
        blinkNextFlipThisFrame_ = flip;
      }
      blinkSeenThisFrame_ = true;
      if (static_cast<int64_t>(phase) % 2 == 0) {
        quads_.pushBox({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h},
                       faded(cmd.color), 0.f);
      }
      break;
    }
    case canvas::DrawCommandKind::strokedRect:
      // `param` is 24.8 fixed point — see `strokedRect` in idl/drawlist.npidl.
      quads_.pushBoxStroke({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h},
                           faded(cmd.color), cmd.aux,
                           static_cast<float>(cmd.param) / 256.f);
      break;
    case canvas::DrawCommandKind::linearGradientRect: {
      // `param` indexes the frame's gradient array. Out of range means a
      // producer and this renderer disagree about the frame, so fall back to
      // the flat colour rather than reading past the array — the command
      // carries it precisely so this case has something honest to draw.
      if (cmd.param < list.gradientCount && list.gradients != nullptr) {
        const canvas::GradientDesc &g = list.gradients[cmd.param];
        withGlass([&] {
          quads_.pushBoxGradient({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h},
                                 faded(g.color0), faded(g.color1), g.angle,
                                 cmd.aux);
        });
      } else {
        withGlass([&] {
          quads_.pushBox({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h},
                         faded(cmd.color), cmd.aux);
        });
      }
      break;
    }
    case canvas::DrawCommandKind::circle:
      quads_.pushCircle({cmd.x + ox, cmd.y + oy}, cmd.aux, faded(cmd.color));
      break;
    case canvas::DrawCommandKind::shadow: {
      // `param` is the blur distance, the hollow bit and where the caster
      // is; `aux` the corner radius it has to match.
      float holeX = 0.f, holeY = 0.f;
      canvas::shadowHoleOffset(cmd.param, holeX, holeY);
      quads_.pushShadow({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h}, cmd.aux,
                        static_cast<float>(cmd.param & canvas::kShadowBlurMask),
                        faded(cmd.color),
                        (cmd.param & canvas::kShadowHollow) != 0,
                        {holeX, holeY});
      break;
    }
    case canvas::DrawCommandKind::line:
      // x,y = p0 and w,h = p1 (see idl/drawlist.npidl). aux carries stroke
      // width when the emitter sets it; 1.5px is the wire default.
      quads_.pushLine({cmd.x + ox, cmd.y + oy}, {cmd.w + ox, cmd.h + oy},
                      cmd.aux > 0.f ? cmd.aux : 1.5f, faded(cmd.color));
      break;
    case canvas::DrawCommandKind::opaqueBounds:
      // Draws nothing; records a promise. Taken only at full opacity and
      // outside every scissor and node offset — a claim made inside a faded
      // or clipped subtree is about pixels the frame may not actually own,
      // and the cost of believing one wrongly is a hole in the desktop.
      if (opacity >= 1.f && openNodes.empty()) {
        opaqueX_ = cmd.x;
        opaqueY_ = cmd.y;
        opaqueW_ = cmd.w;
        opaqueH_ = cmd.h;
      }
      break;
    case canvas::DrawCommandKind::pushClip:
      if (cmd.param & canvas::kClipFixedToWindow) {
        quads_.pushScissor({cmd.x, cmd.y}, {cmd.w, cmd.h});
      } else {
        quads_.pushScissor({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h});
      }
      break;
    case canvas::DrawCommandKind::popClip:
      quads_.popScissor();
      break;
    case canvas::DrawCommandKind::text: {
      // The producer shaped this run and positioned every glyph; all the
      // renderer does is resolve glyph ids to atlas rects. No shaping here
      // means a drawn run cannot drift from the run measured for layout.
      uint32_t first = 0, count = 0;
      if (!sideBufferRange(cmd, list.glyphCount, 0, first, count)) break;
      // On a scaled output every glyph comes from the same face at the
      // device size (`TextRenderer::scaledFont`). A run is nearly always one
      // face, so the lookup is made once per face change, not per glyph.
      const bool scaled = scale_ != 1.f;
      const float dsx = scaled ? static_cast<float>(extent_.width) / logical_.width : 1.f;
      const float dsy = scaled ? static_cast<float>(extent_.height) / logical_.height : 1.f;
      uint32_t lastFont = UINT32_MAX;
      int      rasterFont = -1;
      for (uint32_t g = 0; g < count; ++g) {
        const auto &gi = list.glyphs[first + g];
        TextRenderer::GlyphQuad q;
        if (scaled) {
          if (gi.fontId != lastFont) {
            lastFont = gi.fontId;
            rasterFont = dev_.textRenderer().scaledFont(gi.fontId, scale_);
          }
          if (rasterFont >= 0 &&
              dev_.textRenderer().glyphQuad(static_cast<uint32_t>(rasterFont),
                                            gi.glyphId, (gi.x + ox) * dsx, q)) {
            if (q.size.x <= 0.f || q.size.y <= 0.f) continue;
            // The pen snapped to a device pixel — the glyph rasterized at
            // whatever fraction was left over — and the bitmap's bearing is
            // whole device pixels already: every texel then lands on exactly
            // one pixel, which is the whole difference between this and a
            // 1x glyph stretched. Back to layout units for the vertices; the
            // viewport undoes the division.
            const float penX = q.penX;
            const float penY = std::round((gi.y + oy) * dsy);
            quads_.pushGlyph({(penX + q.bearing.x) / dsx,
                              (penY - q.bearing.y) / dsy},
                             {q.size.x / dsx, q.size.y / dsy}, q.uv0, q.uv1,
                             faded(cmd.color));
            continue;
          }
          // A face that will not load at the device size still draws, from
          // the one the producer named — resampled, as before.
        }
        if (!dev_.textRenderer().glyphQuad(gi.fontId, gi.glyphId,
                                           (gi.x + ox) * dsx, q)) {
          // Silent by design — a run naming a face this renderer does not
          // have draws nothing rather than drawing something wrong. That is
          // the right behaviour and a miserable thing to debug, because the
          // symptom is text that is simply absent. Hence the trace.
          if (canvas::traceFrames()) {
            std::cerr << "glyph miss font=" << gi.fontId
                      << " glyph=" << gi.glyphId << '\n';
          }
          continue;
        }
        if (q.size.x <= 0.f || q.size.y <= 0.f) continue;  // e.g. space
        // Snapped to a device pixel, as the scaled path above does. HarfBuzz
        // advances are fractional (an `l` after "He" in 12px OpenSans lands
        // at 15.594), and the atlas is sampled linearly — so an unsnapped pen
        // smears a one-texel stem across two pixels at 40/60. The fraction
        // is not thrown away: `glyphQuad` rasterized the glyph shifted by it,
        // to the nearest quarter pixel (`canvas::kSubpixelBins`). The
        // bitmap's bearing is whole pixels already.
        const float penX = q.penX / dsx;
        const float penY = std::round((gi.y + oy) * dsy) / dsy;
        quads_.pushGlyph({penX + q.bearing.x, penY - q.bearing.y},
                         q.size, q.uv0, q.uv1, faded(cmd.color));
      }
      break;
    }
    case canvas::DrawCommandKind::mesh: {
      // The producer laid out every vertex (fan pivot, or inner/outer ring
      // pairs); the renderer only converts and triangulates.
      uint32_t first = 0, count = 0;
      if (!sideBufferRange(cmd, list.meshVertexCount, 0, first, count)) break;
      meshPointScratch_.clear();
      meshPointScratch_.reserve(count);
      for (uint32_t i = 0; i < count; ++i) {
        const auto &mv = list.meshVertices[first + i];
        meshPointScratch_.push_back({mv.x + ox, mv.y + oy});
      }
      const auto meshFlags = static_cast<uint32_t>(cmd.aux);
      quads_.pushMesh(meshPointScratch_.data(), count, faded(cmd.color),
                      (meshFlags & 1u) != 0, meshFlags & ~1u);
      break;
    }
    case canvas::DrawCommandKind::polyline: {
      uint32_t first = 0, count = 0;
      if (!sideBufferRange(cmd, list.meshVertexCount, 2, first, count)) break;
      meshPointScratch_.clear();
      meshPointScratch_.reserve(count);
      for (uint32_t i = 0; i < count; ++i) {
        const auto &mv = list.meshVertices[first + i];
        meshPointScratch_.push_back({mv.x + ox, mv.y + oy});
      }
      // h is the stroke width; 0 from an emitter that predates it is 1px.
      quads_.pushPolyline(meshPointScratch_.data(), count, faded(cmd.color),
                          cmd.h > 0.f ? cmd.h : 1.f);
      break;
    }
    case canvas::DrawCommandKind::spatialTriangles: {
      uint32_t first = 0, count = 0;
      if (!sideBufferRange(cmd, list.spatialVertexCount, 3, first, count)) break;
      if (!spatialRunOpen && contentScopes.empty()) {
        // The scene's rect, cut to the scissor in force, in whole layout
        // pixels so the composite samples the resolved scene texel for texel.
        const VkRect2D sc = quads_.scissor();
        float x0 = static_cast<float>(sc.offset.x);
        float y0 = static_cast<float>(sc.offset.y);
        float x1 = x0 + static_cast<float>(sc.extent.width);
        float y1 = y0 + static_cast<float>(sc.extent.height);
        if (spatialSceneW >= 0.f) {
          x0 = std::max(x0, std::floor(spatialSceneX));
          y0 = std::max(y0, std::floor(spatialSceneY));
          x1 = std::min(x1, std::ceil(spatialSceneX + spatialSceneW));
          y1 = std::min(y1, std::ceil(spatialSceneY + spatialSceneH));
        }
        if (x1 <= x0 || y1 <= y0) break;  // nothing of the scene is visible
        quads_.closeSegment();
        spatialRun = {};
        spatialRun.x = x0;
        spatialRun.y = y0;
        spatialRun.w = x1 - x0;
        spatialRun.h = y1 - y0;
        outBoundaries.push_back(
          {Boundary::Kind::Spatial3DBegin, 0.f, x0, y0, x1 - x0, y1 - y0});
        spatialRunOpen = true;
      }
      VkImageView texture = VK_NULL_HANDLE;
      vec2 uv0{0.f, 0.f}, uv1{1.f, 1.f};
      uint32_t texId = 0;
      if (cmd.y == 1.f) {
        const uint32_t maxSide =
          cmd.aux > 0.f ? static_cast<uint32_t>(cmd.aux) : 0u;
        const int resolved = TextureManager::getInstance().resolveSurfaceTexture(
          textureIdFromFloat(cmd.x), maxSide);
        if (resolved > 0) texId = static_cast<uint32_t>(resolved);
      } else {
        texId = textureIdFromFloat(cmd.x);
      }
      if (texId != 0) {
        auto &tm = TextureManager::getInstance();
        texture = tm.getTextureView(texId);
        tm.getTextureUV(texId, uv0, uv1);
      }
      quads_.pushSpatialTriangles(list.spatialVertices + first, count, texture,
                                  uv0, uv1, {ox, oy}, opacity);
      break;
    }
    case canvas::DrawCommandKind::spatialBegin:
      // Where the next scene's triangles land — the rect its pass is drawn
      // in and its composite covers. It moves with the node, and so do the
      // triangles: a `SpatialVertex` carries window pixels, the producer
      // having already projected them, so the node's transform is a
      // translation like any other. Depth needs no clearing here any more:
      // each scene's pass starts from a cleared depth buffer of its own.
      spatialSceneX = cmd.x + ox;
      spatialSceneY = cmd.y + oy;
      spatialSceneW = cmd.w;
      spatialSceneH = cmd.h;
      break;
    case canvas::DrawCommandKind::image:
    case canvas::DrawCommandKind::imageSurface: {
      // Taken up front: an image that turns out not to be drawable still
      // consumed its prefix, or the glass would land on whatever came next.
      const QuadRenderer::Glass glass = takeGlass();
      const vec2 clipHalf = pendingClipHalf;
      const float clipRadius = pendingClipRadius;
      pendingClipHalf = {0.f, 0.f};
      pendingClipRadius = 0.f;
      uint32_t texId = cmd.param;
      if (static_cast<canvas::DrawCommandKind>(cmd.kind) ==
          canvas::DrawCommandKind::imageSurface) {
        const uint32_t maxSide =
          cmd.aux > 0.f ? static_cast<uint32_t>(cmd.aux) : 0u;
        const int resolved =
          TextureManager::getInstance().resolveSurfaceTexture(cmd.param, maxSide);
        if (resolved <= 0) break;
        texId = static_cast<uint32_t>(resolved);
      }
      auto &tm = TextureManager::getInstance();
      VkImageView view = tm.getTextureView(texId);
      if (view == VK_NULL_HANDLE) break;
      // UVs from the manager, not [0,1]: an atlased image is a cell inside a
      // shared page, and sampling the whole page would draw the neighbours.
      vec2 uv0, uv1;
      tm.getTextureUV(texId, uv0, uv1);
      quads_.setGlass(glass);
      quads_.pushImage({cmd.x + ox, cmd.y + oy}, {cmd.w, cmd.h}, uv0, uv1,
                       faded(cmd.color), view, clipHalf, clipRadius);
      quads_.setGlass({});
      break;
    }
    case canvas::DrawCommandKind::beginBackdropBlur: {
      // Split so the GPU can end pass → blur → continue. The next segment
      // opens with a full-frame-UV composite of the glass rect.
      quads_.closeSegment();
      // Glass, if the view asked for it, comes from the prefix. Only glass
      // makes a zero radius mean anything: a sharp capture to bend. Without
      // it zero is a producer that said nothing, and 8 is what it always got.
      const QuadRenderer::Glass glass = takeGlass();
      const float radius =
        cmd.aux > 0.f ? cmd.aux : (glass.active() ? 0.f : 8.f);
      outBoundaries.push_back({Boundary::Kind::Backdrop, radius});
      // `param` is the corner radius of the surface this frost sits under —
      // whole pixels, which is all a corner is ever specified in.
      // Adaptive strength is the colour's alpha byte (R is the low byte).
      pushBlurComposite(cmd.x + ox, cmd.y + oy, cmd.w, cmd.h, viewW, viewH,
                        radius, static_cast<float>(cmd.param), glass,
                        static_cast<float>(cmd.color >> 24) / 255.f,
                        canvas::decodeSaturation(
                          static_cast<uint8_t>(cmd.color & 0xffu)));
      break;
    }
    case canvas::DrawCommandKind::endBackdropBlur:
      // Bookkeeping / future nesting — no GPU work.
      break;

    case canvas::DrawCommandKind::beginContentBlur: {
      // The subtree lands in its own segment, drawn into the offscreen target
      // rather than the frame, so nothing is composited here.
      quads_.closeSegment();
      outBoundaries.push_back(
        {Boundary::Kind::ContentBegin, cmd.aux > 0.f ? cmd.aux : 8.f});
      // Stored already translated: the matching End composites this rect, and
      // by then the node offset may have moved on.
      canvas::DrawCommand scope = cmd;
      scope.x += ox;
      scope.y += oy;
      contentScopes.push_back(scope);
      break;
    }
    case canvas::DrawCommandKind::endContentBlur: {
      if (contentScopes.empty()) break;
      const canvas::DrawCommand open = contentScopes.back();
      contentScopes.pop_back();
      // A compositor frost plate is the one scope whose End carries an
      // adaptive strength (`.blur()` sends 0) — not the one with a corner: a
      // docked panel is square, and taken for a `.blur()` it was padded out
      // over the margin of desktop round it and frosted the whole canvas.
      // A plate is blurred whole and cut once, by the composite below:
      // punching the capture to the outline first blurred transparency into
      // the corners, and the sharp desktop showed through them. Only with no
      // blur — the capture is drawn as it is — does it need cutting here.
      const bool plate = cmd.param > 0;
      if (plate && open.param > 0 &&
          (!blur_.ready() || !blur_.sceneReady())) {
        quads_.pushCornerMask({open.x, open.y}, {open.w, open.h},
                              static_cast<float>(open.param));
      }
      quads_.closeSegment();
      const float radius = open.aux > 0.f ? open.aux : 8.f;
      outBoundaries.push_back({Boundary::Kind::ContentEnd, radius});

      // Grown by three sigma on every side: a blurred view's edge fades
      // *outward*, and clipping the composite to the layout rect would slice
      // that falloff off square, which is the one artefact that makes a blur
      // read as a bug rather than as softness.
      // Not a plate's, which is cut to its own rect: what lies around it in
      // the canvas is the margin of desktop it was captured with so that its
      // edges blur against what is really there (`CanvasSurface::setFrostRect`).
      const float pad = plate ? 0.f : std::ceil(radius * 3.f);
      const float x0 = std::max(0.f, open.x - pad);
      const float y0 = std::max(0.f, open.y - pad);
      const float x1 = std::min(viewW, open.x + open.w + pad);
      const float y1 = std::min(viewH, open.y + open.h + pad);
      // Refraction rides on the End: the rim it bends is the composite's
      // outline, which is only the view's own edge on a surface that is
      // nothing but the frost (a compositor plate). Padded by 3σ anywhere
      // else, the bend would land in the fade outside the view.
      // Adaptive strength on the End, in 1/255ths, beside the refraction
      // and for the same reason: only a compositor plate — an opaque capture
      // of the desktop — sets it. A `.blur()` composites a subtree's own
      // silhouette, and compressing that would just grey the view.
      // A plate has no fill of its own to draw a rim on, so it bends and
      // lights in one. Its frost rides in the End's `w`, its rim in `y` and
      // its magnification in `x`, all unused otherwise — and all zero from a
      // `.blur()`, which composites flat and unlit, as it always has.
      const float refractPx = std::max(0.f, cmd.aux);
      pushBlurComposite(x0, y0, x1 - x0, y1 - y0, viewW, viewH, radius,
                        static_cast<float>(open.param),
                        {.refractPx = refractPx,
                         .rim = std::clamp(cmd.y, 0.f, 1.f),
                         .frost = std::clamp(cmd.w, 0.f, 1.f),
                         .magnify = std::clamp(cmd.x, 1.f, 4.f)},
                        static_cast<float>(std::min(cmd.param, 255u)) / 255.f,
                        // The plate's saturation, in the End's `h`: 0 from
                        // anything that does not set it, which is unchanged.
                        cmd.h > 0.f ? std::min(cmd.h, 4.f) : 1.f);
      break;
    }
    }
  }
  closeSpatialRun();

  // A list that ends with nodes still open is not a protocol error to punish
  // — it is what a producer that ran out of arena mid-frame publishes. Close
  // them here so the scissor stack is balanced whatever arrives, rather than
  // leaving the next frame clipped to the leftovers of this one.
  while (!openNodes.empty()) {
    if (openNodes.back().clipped) quads_.popScissor();
    openNodes.pop_back();
  }
  sweepSceneState();

  // Last, so it shapes everything the frame ended up containing. The mask rect
  // is grown past whichever edge should stay square: the curve then falls
  // outside the surface and only the corners that remain inside are rounded.
  // A title bar rounds its top two and joins the content below it flush; the
  // content rounds its bottom two and meets the bar the same way.
  if (cornerRadius_ > 0.f && (cornerTop_ || cornerBottom_)) {
    const float r = cornerRadius_;
    const float top = cornerTop_ ? 0.f : -r;
    const float bottom = cornerBottom_ ? 0.f : r;
    quads_.pushCornerMask({0.f, top}, {viewW, viewH - top + bottom}, r);
  }
  quads_.end();
}

void RenderWindow::sweepSceneState()
{
  /// How many replays a node may go undrawn before its state is dropped.
  /// About half a minute at a display rate — long enough that a hidden panel
  /// keeps its scroll position across a visit somewhere else, short enough
  /// that a list scrolled through for hours does not accumulate a row's worth
  /// of state per row.
  constexpr uint64_t kRetainReplays = 1800;
  /// Swept in batches. The map is small and the scan is cheap, but it is on
  /// the frame path and there is nothing to gain by walking it every frame.
  constexpr uint64_t kSweepEvery = 300;

  if (sceneReplayIndex_ % kSweepEvery != 0) return;
  if (sceneReplayIndex_ <= kRetainReplays) return;
  const uint64_t cutoff = sceneReplayIndex_ - kRetainReplays;
  for (auto it = sceneState_.begin(); it != sceneState_.end();) {
    // Never the node under the pointer or the one holding a press: those are
    // live even on a frame that happened not to draw them.
    const bool live = it->first == hoveredNode_ || it->first == pressedNode_;
    it = (!live && it->second.lastSeen < cutoff) ? sceneState_.erase(it)
                                                 : std::next(it);
  }
}

void RenderWindow::resetSceneState()
{
  sceneState_.clear();
  sceneNodes_.clear();
  hoveredNode_        = 0;
  pressedNode_        = 0;
  sceneAnimationTime_ = -1.0;
}

bool RenderWindow::updateSceneHover(float pointerX, float pointerY)
{
  // Innermost wins, same as scrolling: `sceneNodes_` is pre-order, so the
  // last node containing the point is the deepest one. Nodes that declare no
  // tint are skipped rather than hovered — a scroll container is not a
  // control, and letting it swallow the hover would stop the rows inside it
  // from ever lighting up.
  uint32_t hovered = 0;
  for (const auto &node : sceneNodes_) {
    if (node.hoverTint == 0 && node.pressTint == 0 &&
        (node.flags & canvas::kSceneNodeHitTest) == 0)
      continue;
    if (pointerX < node.x || pointerX >= node.x + node.w) continue;
    if (pointerY < node.y || pointerY >= node.y + node.h) continue;
    // Drawn there is not the same as visible there — see `clipX0`.
    if (!node.visibleAt(pointerX, pointerY)) continue;
    hovered = node.id;
  }
  if (hovered == hoveredNode_) return false;
  hoveredNode_ = hovered;
  return true;
}

bool RenderWindow::updateScenePress(bool pressed)
{
  // The press belongs to the node it started in and stays there until
  // release, so dragging off a control and back does not hand the press to
  // whatever the pointer crossed. Whether it *draws* pressed additionally
  // requires the pointer to still be inside it — which is what makes
  // "dragged off, released elsewhere" read as a cancel.
  const uint32_t was = pressedNode_;
  pressedNode_       = pressed ? hoveredNode_ : 0;
  return pressedNode_ != was;
}

bool RenderWindow::scrollSceneNode(float pointerX, float pointerY,
                                   float deltaX, float deltaY,
                                   bool ignoreWheelClaims)
{
  // One detent of a wheel. Chosen to match what a line of text costs to read
  // past rather than derived from anything — a scroll that moves by a
  // fraction of a line feels broken, and one that moves by a screen feels
  // like a page key.
  //
  // 72 rather than 48 because both input paths now deliver one notch per
  // detent (see the scroll callback in `app_window.cpp`). GLFW's Wayland
  // backend used to hand this 1.5 per detent, so windowed apps have always
  // travelled 72 px and only client-mode apps travelled 48; this is the
  // number that was already on screen, now written down where it is applied.
  constexpr float kPixelsPerNotch = 72.f;

  // The chain under the pointer, innermost first. A wheel belongs to the
  // innermost thing that wants it, and if that thing cannot use it, to the
  // next one out — an inner pane already at its end must not swallow the
  // notch and deadlock the page behind it.
  //
  // `sceneNodes_` is pre-order, so walking it backwards yields exactly that
  // order for the nodes containing a point.
  constexpr uint32_t kScrolls =
    canvas::kSceneNodeScrollX | canvas::kSceneNodeScrollY;
  for (auto it = sceneNodes_.rbegin(); it != sceneNodes_.rend(); ++it) {
    const canvas::SceneNodeRect &node = *it;
    if (!(node.flags & (kScrolls | canvas::kSceneNodeWheel))) continue;
    if (pointerX < node.x || pointerX >= node.x + node.w) continue;
    if (pointerY < node.y || pointerY >= node.y + node.h) continue;
    // Same rule hover follows: a notch belongs to what is under the pointer
    // on screen, not to a container scrolled out from under a clip.
    if (!node.visibleAt(pointerX, pointerY)) continue;

    if (node.flags & canvas::kSceneNodeWheel) {
      // The producer wants this one. Decline the whole event rather than
      // looking further out: only the producer knows whether its widget will
      // actually take the notch, and it walks the same chain from here with
      // that knowledge. If it declines too it hands the event back with
      // `ignoreWheelClaims`, which is what skips this branch on the way in.
      if (!ignoreWheelClaims) return false;
      continue;
    }

    auto       &state = sceneState_[node.id];
    const float wasX = state.targetX, wasY = state.targetY;

    // Clamped to what there is to see. `max(0, …)` matters: content smaller
    // than its viewport has nowhere to go, and without the clamp it would
    // scroll to a negative extent and drift off the top.
    //
    // Applied to the target rather than the position: notches land while the
    // last one is still easing, and each should extend the journey rather
    // than restart it from wherever the animation happens to be.
    const bool scrollsX = (node.flags & canvas::kSceneNodeScrollX) != 0;
    const bool scrollsY = (node.flags & canvas::kSceneNodeScrollY) != 0;

    // A mouse wheel has one axis and it is the vertical one. A container that
    // scrolls only sideways — a row of cards, a filmstrip — would therefore
    // never move for the input most people have, which is not a preference to
    // be configured but a control that does nothing. Every desktop resolves it
    // the same way: over a horizontal-only container, the vertical wheel
    // drives the axis it does have.
    //
    // Only when there is no genuine horizontal delta to prefer, so a touchpad
    // or a tilt wheel still says which way it meant, and only when the node
    // does not also scroll vertically — there the two axes are separate and
    // borrowing one for the other would move the wrong thing.
    const float wheelX =
      (scrollsX && !scrollsY && deltaX == 0.f) ? deltaY : deltaX;

    if (scrollsY) {
      const float limit = std::max(0.f, node.contentH - node.h);
      state.targetY =
        std::clamp(state.targetY - deltaY * kPixelsPerNotch, 0.f, limit);
    }
    if (scrollsX) {
      const float limit = std::max(0.f, node.contentW - node.w);
      state.targetX =
        std::clamp(state.targetX - wheelX * kPixelsPerNotch, 0.f, limit);
    }
    if (state.targetX != wasX || state.targetY != wasY) return true;
    // Pinned at its end: keep going outward.
  }
  return false;
}

namespace {
// 1/e every 75ms, so a scroll arrives in about a fifth of a second — see
// `advanceSceneAnimations`.
constexpr double kDefaultScrollEasing = 0.075;
std::atomic<double> gScrollEasing{kDefaultScrollEasing};

/// `LAVA_SCROLL_EASING`: milliseconds, or `off`/`none`/`0`. Nothing, or
/// something unreadable, is no override.
std::optional<double> scrollEasingOverride() {
  const char *raw = std::getenv("LAVA_SCROLL_EASING");
  if (raw == nullptr || *raw == '\0') return std::nullopt;
  const std::string value(raw);
  if (value == "off" || value == "none") return 0.0;
  char *end = nullptr;
  const double ms = std::strtod(raw, &end);
  if (end == raw || ms < 0.0) return std::nullopt;
  return std::min(ms, 2000.0) / 1000.0;
}
}  // namespace

void RenderWindow::setScrollEasing(double seconds)
{
  gScrollEasing.store(std::clamp(seconds, 0.0, 2.0));
}

double RenderWindow::scrollEasing()
{
  // Read once: it is asked every frame.
  static const std::optional<double> override = scrollEasingOverride();
  return override ? *override : gScrollEasing.load();
}

bool RenderWindow::advanceSceneAnimations(
  double now, std::vector<canvas::SceneNodeOffset> &outMoved,
  std::vector<uint32_t> &outFinished)
{
  // Time constant of an exponential approach: the remaining distance falls by
  // 1/e every 75ms, so a scroll arrives in about a fifth of a second without
  // ever quite stopping — which is why the snap threshold below exists.
  //
  // Framed as a decay rather than a duration on purpose: a new notch mid-flight
  // moves the target and the same curve keeps running, where a fixed-duration
  // tween would have to decide whether to restart, extend, or blend.
  // The default is `kDefaultScrollEasing`; see `scrollEasing` for how it is
  // changed, and for 0.
  const double kTau = scrollEasing();
  /// Below this the animation is over. Half a pixel cannot be seen, and
  /// chasing the last of an exponential would repaint forever.
  constexpr float kSnap = 0.5f;

  const double dt = sceneAnimationTime_ < 0.0 ? 0.0 : now - sceneAnimationTime_;
  sceneAnimationTime_ = now;
  // Frame-rate independent: the fraction covered depends on elapsed time, not
  // on how many times this happened to be called.
  // No easing is the whole distance at once — on the frame the notch
  // arrives, even the first one, which has no elapsed time to scale by.
  const float alpha =
    kTau <= 0.0 ? 1.f
    : dt > 0.0 ? static_cast<float>(1.0 - std::exp(-dt / kTau)) : 0.f;

  // Asymmetric on purpose. A highlight that fades *in* slowly reads as lag —
  // the pointer is already there and the interface has not agreed yet —
  // while one that fades *out* quickly reads as a flicker when the pointer
  // crosses a list. Fast to acknowledge, unhurried to let go — except on
  // nodes that set `kSceneNodeHoverSnap`, which drop the tint the frame
  // the pointer leaves. A file-list row or a menu item is that node:
  // lingering full-width chips stack into a trail. A button is not.
  constexpr double kTintFadeIn  = 0.055;
  constexpr double kTintFadeOut = 0.12;
  /// One step of 8-bit alpha. Below this the difference cannot be drawn, so
  /// continuing to animate would ask for frames that change nothing.
  constexpr float kTintSnap = 1.f / 255.f;
  /// What a producer gets when it declares an animation without a time
  /// constant. Slower than a tint because these move things rather than
  /// shade them, and a translation that lands as fast as a highlight reads
  /// as a jump.
  constexpr double kDeclaredTau = 0.11;
  /// What a timed animation gets when it names no duration. Long enough to be
  /// followed by eye, short enough not to be waited on.
  constexpr double kDeclaredDuration = 0.28;

  const auto easeTint = [&](float &value, float target) {
    const double tau = target > value ? kTintFadeIn : kTintFadeOut;
    const float  a =
      dt > 0.0 ? static_cast<float>(1.0 - std::exp(-dt / tau)) : 0.f;
    if (std::abs(target - value) < kTintSnap) {
      const bool moved = value != target;
      value            = target;
      return moved;
    }
    value += (target - value) * a;
    return true;
  };

  bool animating = false;
  for (auto &[id, state] : sceneState_) {
    // Pressed draws only while the pointer is still inside, which is what
    // makes dragging off a control read as a cancel.
    const float hoverTarget = hoveredNode_ == id ? 1.f : 0.f;
    const float pressTarget =
      pressedNode_ == id && hoveredNode_ == id ? 1.f : 0.f;
    if (hoverTarget == 0.f && state.hoverSnap) {
      if (state.hoverAmount != 0.f) {
        state.hoverAmount = 0.f;
        animating         = true;
      }
    } else if (easeTint(state.hoverAmount, hoverTarget)) {
      animating = true;
    }
    if (easeTint(state.pressAmount, pressTarget)) animating = true;

    // Producer-declared properties. The producer named a destination and
    // stopped thinking about it; getting there is this loop's job, which is
    // why it keeps working while that process is busy or stopped.
    const auto arrived = [&] {
      if (!state.animationRunning) return;
      if (state.opacity != state.targetOpacity) return;
      if (state.translateX != state.targetTranslateX) return;
      if (state.translateY != state.targetTranslateY) return;
      state.animationRunning = false;
      outFinished.push_back(id);
    };

    if (state.animationSeen && state.animationTimed) {
      const double duration =
        state.animationTau > 0.f ? state.animationTau : kDeclaredDuration;
      if (state.animationStart >= 0.0) {
        const auto  elapsed = static_cast<float>(now - state.animationStart);
        const float t = std::clamp(elapsed / static_cast<float>(duration), 0.f,
                                   1.f);
        const float e = easeInOutCubic(t);
        // Interpolated from the recorded start, never accumulated from the
        // last frame: an interpolation cannot drift, and it lands on exactly
        // the target at t = 1 rather than approaching it.
        state.opacity =
          state.startOpacity + (state.targetOpacity - state.startOpacity) * e;
        state.translateX =
          state.startTranslateX
          + (state.targetTranslateX - state.startTranslateX) * e;
        state.translateY =
          state.startTranslateY
          + (state.targetTranslateY - state.startTranslateY) * e;
        if (t < 1.f) {
          animating = true;
        } else {
          // Assigned, not left to the interpolation. `start + (target -
          // start) * 1` is the target only up to rounding, and "has it
          // arrived" is answered by comparing against the target exactly.
          state.opacity        = state.targetOpacity;
          state.translateX     = state.targetTranslateX;
          state.translateY     = state.targetTranslateY;
          state.animationStart = -1.0;  // arrived; stop asking for frames
          arrived();
        }
      }
    } else if (state.animationSeen) {
      const double tau =
        state.animationTau > 0.f ? state.animationTau : kDeclaredTau;
      const float a =
        dt > 0.0 ? static_cast<float>(1.0 - std::exp(-dt / tau)) : 0.f;
      const auto ease = [&](float &value, float target, float snap) {
        if (std::abs(target - value) < snap) {
          const bool moved = value != target;
          value            = target;
          return moved;
        }
        value += (target - value) * a;
        return true;
      };
      // Opacity snaps below one step of 8-bit alpha; translation below a
      // quarter pixel. Both are "no longer drawable", just in their own
      // units.
      if (ease(state.opacity, state.targetOpacity, 1.f / 255.f)) {
        animating = true;
      }
      if (ease(state.translateX, state.targetTranslateX, 0.25f)) {
        animating = true;
      }
      if (ease(state.translateY, state.targetTranslateY, 0.25f)) {
        animating = true;
      }
      // A decay has no moment of arrival of its own; the snap below one
      // drawable step is what stands in for one.
      arrived();
    }

    // How far this node may travel *right now*, given what the producer has
    // actually drawn. Unlimited unless it said otherwise, so a producer that
    // emits its whole content is unaffected.
    float reachable = state.targetY;
    if (state.extentKnown) {
      const auto node = std::find_if(
        sceneNodes_.begin(), sceneNodes_.end(),
        [&](const canvas::SceneNodeRect &rect) { return rect.id == id; });
      if (node != sceneNodes_.end()) {
        reachable = std::clamp(state.targetY, state.emittedTop,
                               std::max(state.emittedTop,
                                        state.emittedBottom - node->h));
      }
    }

    const float dx = state.targetX - state.scrollX;
    const float dy = reachable - state.scrollY;
    if (std::abs(dx) < kSnap && std::abs(dy) < kSnap) {
      // Either the last of an approach, or a position the replay set outright
      // and nobody has told the producer about — see `scrollReport`. The
      // second has no movement of its own to be noticed by, which is why it
      // has to be asked for.
      if (dx != 0.f || dy != 0.f || state.scrollReport) {
        state.scrollX      = state.targetX;
        state.scrollY      = reachable;
        state.scrollReport = false;
        outMoved.push_back({id, state.scrollX, state.scrollY});
      }
      continue;
    }
    // A step that moves reports where it got to, which covers the snap too.
    state.scrollReport = false;
    state.scrollX += dx * alpha;
    state.scrollY += dy * alpha;
    outMoved.push_back({id, state.scrollX, state.scrollY});
    animating = true;
  }
  // Note what `reachable` does to this: a node that has caught up to the last
  // row its producer drew reports *settled*, not animating, even with a
  // further target outstanding. That matters — claiming to animate would ask
  // for another frame at the display rate against a producer that may be
  // stopped and will never draw the next row. Its next publish repaints, the
  // reachable bound moves, and the scroll picks up where it left off.
  return animating;
}

bool RenderWindow::choosePartialRects()
{
  std::vector<canvas::DamageRect> tiles;
  // False: the frame could not be compared — blurred, sampled a live
  // surface, drew 3D, zoomed, resized — and is drawn whole.
  if (!damage_.frameRects(tiles)) return false;

  // Tiles are layout pixels; the pass is in framebuffer pixels. Outward, so a
  // scaled edge never leaves half a pixel of the old frame behind.
  const float sx = static_cast<float>(extent_.width) / static_cast<float>(logical_.width);
  const float sy = static_cast<float>(extent_.height) / static_cast<float>(logical_.height);
  partialRects_.clear();
  uint64_t area = 0;
  for (const auto &t : tiles) {
    const int32_t x0 = std::max(0, static_cast<int32_t>(std::floor(t.x * sx)));
    const int32_t y0 = std::max(0, static_cast<int32_t>(std::floor(t.y * sy)));
    const int32_t x1 = std::min(static_cast<int32_t>(extent_.width),
                                static_cast<int32_t>(std::ceil((t.x + t.width) * sx)));
    const int32_t y1 = std::min(static_cast<int32_t>(extent_.height),
                                static_cast<int32_t>(std::ceil((t.y + t.height) * sy)));
    if (x1 <= x0 || y1 <= y0) continue;
    partialRects_.push_back(
      {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}});
    area += static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
  }
  // Past half the window a partial frame saves little and costs a load of
  // the old one — and each rectangle records the frame's batches again.
  const uint64_t whole = static_cast<uint64_t>(extent_.width) * extent_.height;
  if (area * 2 > whole) return false;
  // Many small rectangles: one box around them, drawn once.
  if (partialRects_.size() > kMaxPartialRects) {
    int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = 0, y1 = 0;
    for (const auto &r : partialRects_) {
      x0 = std::min(x0, r.offset.x);
      y0 = std::min(y0, r.offset.y);
      x1 = std::max(x1, r.offset.x + static_cast<int32_t>(r.extent.width));
      y1 = std::max(y1, r.offset.y + static_cast<int32_t>(r.extent.height));
    }
    partialRects_.assign(
      1, {{x0, y0}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}});
  }
  return true;
}

void RenderWindow::recordPartialRedraw(VkCommandBuffer commandBuffer)
{
  // Nothing changed: the frame already there is this frame. Nothing to load,
  // draw or resolve.
  if (partialRects_.empty()) return;

  // One pass over the box around every rectangle, so it resolves exactly
  // that; inside it, each rectangle is cleared and drawn on its own, and
  // what lies between them is the old frame, loaded and resolved unchanged.
  int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = 0, y1 = 0;
  for (const auto &r : partialRects_) {
    x0 = std::min(x0, r.offset.x);
    y0 = std::min(y0, r.offset.y);
    x1 = std::max(x1, r.offset.x + static_cast<int32_t>(r.extent.width));
    y1 = std::max(y1, r.offset.y + static_cast<int32_t>(r.extent.height));
  }
  const VkRect2D box{{x0, y0},
                     {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
  beginMainRenderPass(commandBuffer, /*clear=*/false, &box);
  {
    CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "Partial redraw");
    // The same clear the whole frame starts with, so a translucent window
    // composites over nothing in the redrawn part rather than over itself.
    VkClearAttachment clear{
      .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
      .colorAttachment = 0,
      .clearValue = {.color = {{0.0f, 0.0f, 0.0f, transparent_ ? 0.0f : 1.0f}}},
    };
    for (const VkRect2D &rect : partialRects_) {
      VkClearRect clearRect{.rect = rect, .baseArrayLayer = 0, .layerCount = 1};
      vkCmdClearAttachments(commandBuffer, 1, &clear, 1, &clearRect);
      quads_.setDamageClip(rect);
      quads_.drawSegment(commandBuffer, 0);
    }
    quads_.clearDamageClip();
  }
  endMainRenderPass(commandBuffer);
  VkRect2D fullScissor{.offset = {0, 0}, .extent = getExtent()};
  vkCmdSetScissor(commandBuffer, 0, 1, &fullScissor);
}

double RenderWindow::blinkClock()
{
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double RenderWindow::blinkDeadline() const
{
  if (nextBlinkFlip_ < 0) return -1.0;
  return std::max(0.0, nextBlinkFlip_ - blinkClock());
}

void RenderWindow::render(const canvas::DrawList &list)
{
  ZoneScopedN("RenderWindow::render");
  ZoneValue(list.commandCount);
  // Held for the whole frame. Shared, so other windows draw alongside this
  // one; it excludes only the device-wide steps — atlas growth, garbage
  // collection, resize — which now run between frames rather than inside one.
  // See `RenderDevice::frameMutex_`.
  auto frameLock = dev_.lockForFrame();

  // Each boundary below is a point where the GPU has to stop drawing the frame
  // and do something else. Segment i is drawn, boundaries[i] runs, then segment
  // i+1 — whose first quad is usually the composite of whatever the boundary
  // produced: a blur's, or a 3D scene's from its own pass.
  //
  // Sizing has to happen *before* replay, not after: replay bakes the
  // composite quads' UVs, and those depend on the allocation. Reallocating
  // also waits on every frame in flight, so it cannot happen mid-recording
  // either. Hence a cheap pre-scan for the radii.
  //
  // Ahead of everything else because *whether* there is a blur decides where
  // this frame's segments resolve, and that decides which framebuffers are
  // used — see `directToExport`.
  //
  // The *finest* radius drives the allocation, since that is the one needing
  // the most resolution; wider blurs then take a sub-region at their own
  // coarser grid rather than forcing the fine one down to theirs.
  float finestRadius = BlurPass::kMaxRadius;
  bool  anyBlur      = false;
  // A backdrop with no radius right after a `Glass` prefix: glass over a
  // sharp backdrop, which bends a window-sized capture rather than the
  // pyramid's half-size one. The same test replay makes for the radius.
  bool  anySharp     = false;
  // A 3D scene's targets have to exist before replay, which composites them.
  bool  anySpatial   = false;
  for (size_t cmdIndex = 0; cmdIndex < list.commandCount; ++cmdIndex) {
    const auto kind =
      static_cast<canvas::DrawCommandKind>(list.commands[cmdIndex].kind);
    if (kind == canvas::DrawCommandKind::spatialTriangles) anySpatial = true;
    if (kind != canvas::DrawCommandKind::beginBackdropBlur &&
        kind != canvas::DrawCommandKind::beginContentBlur) {
      continue;
    }
    if (kind == canvas::DrawCommandKind::beginBackdropBlur && cmdIndex > 0 &&
        list.commands[cmdIndex].aux <= 0.f &&
        static_cast<canvas::DrawCommandKind>(list.commands[cmdIndex - 1].kind) ==
          canvas::DrawCommandKind::glass) {
      anySharp = true;
    }
    anyBlur = true;
    const float aux = list.commands[cmdIndex].aux;
    finestRadius = std::min(finestRadius, aux > 0.f ? aux : 8.f);
  }

  // A window that has just started or stopped blurring changes where its
  // frames land, and the framebuffers naming the old target are still in use
  // by whatever is on the GPU. Rare — it takes an overlay opening or a frost
  // being switched off — and the stall is the price of not rebuilding a
  // framebuffer out from under a frame in flight.
  const bool moved = anyBlur != frameBlurs_ && exportIsRenderable();
  if (moved) waitForAllFrames();
  frameBlurs_ = anyBlur;
  if (moved) syncResolveTarget();

  // Wait for *this* frame slot only (2-in-flight). The other slot may still be
  // on the GPU while we fill host-visible buffers for this one.
  waitForInFlightFrame();

  // A window with nowhere else to put its frame copies it into the staging
  // buffer every frame, so that one has to exist before recording begins. Every
  // other window — presenting, or exporting to a dma-buf — allocates one only if
  // something asks it for pixels. See `ensureStagingBuffer`.
  if (!windowed_ && exportTarget_ == nullptr && !sampledTarget_) ensureStagingBuffer();

  // Claim this frame's submission index *before* recording anything, not just
  // before the submit.
  //
  // `destroyImageDeferred` stamps a resource with "the index the next
  // submission will take" and means by it: every submission from here on was
  // recorded after these handles were nulled, so none of them can name the
  // resource. Claiming late broke that. A frame could be half-recorded —
  // already naming an image — and only pick up its index afterwards, landing
  // *above* the stamp and so counting as proof the resource was already dead.
  // `collectGarbage` then freed an image the GPU was about to read.
  //
  // Claimed here, a frame that began before the stamp is numbered below it and
  // holds the resource alive; one that began after cannot name it at all.
  slotSubmission_[currentFrame_] = dev_.nextSubmission();

  const auto ext = getExtent();
  // The producer laid this list out in layout pixels, so that is what it is
  // replayed against; the framebuffer may be bigger, and only the viewport
  // knows (`QuadRenderer::setDeviceScale`).
  const float viewW = static_cast<float>(logical_.width);
  const float viewH = static_cast<float>(logical_.height);
  quads_.setDeviceScale(static_cast<float>(ext.width) / viewW,
                        static_cast<float>(ext.height) / viewH);
  // A blur radius is a layout length, and the blur runs on framebuffer
  // pixels.
  const auto deviceRadius = [this](float radius) {
    return std::min(radius * scale_, BlurPass::kMaxRadius);
  };

  sharpGlass_ = false;
  if (anyBlur) {
    blur_.ensureSize(ext.width, ext.height, deviceRadius(finestRadius));
    sharpGlass_ = anySharp && blur_.ensureSharp();
    // A content blur draws its subtree into the capture target, which is
    // smaller than the window — told here rather than inside the blur, because
    // it is the quad renderer that records the viewport.
    quads_.setSceneTargetScale(BlurPass::captureScale());
  }

  if (anySpatial) ensureSpatialTargets();

  std::vector<Boundary> boundaries;
  const auto replayStart = std::chrono::steady_clock::now();
  replayDrawList(list, viewW, viewH, boundaries);
  // A frame with no blinking rect ends the blink: the field lost focus, or
  // the caret became a selection. The next one to appear starts shown.
  blinkActive_ = blinkActive_ && blinkSeenThisFrame_;
  nextBlinkFlip_ = blinkSeenThisFrame_ ? blinkNextFlipThisFrame_ : -1.0;
  // Replay has just named this frame's textures; this is the index the frame
  // will be submitted under.
  TextureManager::getInstance().noteWindowSampled(
    this, slotSubmission_[currentFrame_]);
  // The blur result's slot in the texture table is written now, before a
  // command is recorded — not after each capture, where it used to be. By
  // then the table is bound for the segments already drawn, and updating a
  // bound set without UPDATE_AFTER_BIND invalidates the command buffer: the
  // validation layer reported it on every frame that blurred. Writing it early
  // is the same answer, since a frame has one result image however many
  // blurs it runs (`ensureSize` above is the only thing that replaces it) —
  // each capture overwrites its pixels, which the draws between them read in
  // order. Same condition as the boundaries below, so a frame that cannot
  // blur still leaves the view unset and skips its composites.
  if (anyBlur && blur_.ready() && blur_.sceneReady()) {
    quads_.setBlurResultView(blur_.resultView(), blur_.sampler());
    if (sharpGlass_) quads_.setSharpResultView(blur_.sharpView(), blur_.sampler());
  }
  quads_.setReplayCpuUs(static_cast<uint64_t>(
    std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - replayStart).count()));

  // Only a frame somebody composites partially is worth the tally. Counted
  // before the submit, and kept if the submit throws: the next frame is then
  // compared against one that never reached the buffer, and the difference
  // between the two is still in what is pending.
  //
  // A profiling build counts it for every window, windowed ones too: the
  // share of tiles that changed is what a partial redraw would save, and it
  // is the windowed app that has the one timeline to read it against.
#ifdef TRACY_ENABLE
  constexpr bool tallyForTrace = true;
#else
  constexpr bool tallyForTrace = false;
#endif
  //
  // And every window counts it when partial redraw is on, which is the
  // default: it is what says which part of the frame to draw.
  static const bool partialRedraw = [] {
    const char *v = std::getenv("LAVA_PARTIAL_REDRAW");
    return v == nullptr || std::strcmp(v, "0") != 0;
  }();
  if ((!windowed_ && exportTarget_ != nullptr) || tallyForTrace || partialRedraw) {
    ZoneScopedN("Frame damage");
    // Counted in layout pixels, which is what the batches were recorded in;
    // `takeDamage` hands it out in buffer pixels.
    damage_.begin(logical_.width, logical_.height);
    if (anyBlur || sampledLiveSurface_) damage_.markAll();
    else quads_.accumulateDamage(damage_);
    damage_.end();
    TracyPlot(damagePlotName_.c_str(), damage_.changedFraction() * 100.0);
  }
  partialFrame_ = partialRedraw && partialBaseline_ && choosePartialRects();

  submitFrame(
    [&](VkCommandBuffer commandBuffer, u32 /*imageIndex*/) {
      const auto extent = getExtent();

      if (partialFrame_) {
        recordPartialRedraw(commandBuffer);
        return;
      }

      // Always open the clear pass so an empty first segment still clears the
      // framebuffer before a leading blur.
      beginMainRenderPass(commandBuffer, /*clear=*/true);
      {
        CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "Segment");
        quads_.drawSegment(commandBuffer, 0);
      }

      uint32_t segment = 0;
      for (const auto &b : boundaries) {
        ++segment;
        // A 3D scene: its segment into its own multisampled pass, then the
        // main pass again, whose next segment opens with the composite. With
        // no targets (they could not be made) the scene draws nothing and
        // the main pass simply carries on.
        if (b.kind == Boundary::Kind::Spatial3DBegin) {
          if (spatialTargetsReady()) {
            endMainRenderPass(commandBuffer);
            beginSpatialPass(commandBuffer, b);
            CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "3D scene");
            quads_.setSpatialPass(true);
            quads_.drawSegment(commandBuffer, segment);
            quads_.setSpatialPass(false);
          }
          continue;
        }
        if (b.kind == Boundary::Kind::Spatial3DEnd) {
          if (spatialTargetsReady()) {
            vkCmdEndRenderPass(commandBuffer);
            beginMainRenderPass(commandBuffer, /*clear=*/false);
          }
          CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "Segment");
          quads_.drawSegment(commandBuffer, segment);
          continue;
        }
        if (!blur_.ready() || !blur_.sceneReady()) {
          // No blur resources: draw the segment unblurred rather than
          // half-executing a boundary and leaving passes unbalanced.
          quads_.drawSegment(commandBuffer, segment);
          continue;
        }

        switch (b.kind) {
        case Boundary::Kind::Backdrop:
          // The frame so far *is* the source, so it has to be resolved before
          // it can be read.
          endMainRenderPass(commandBuffer);
          {
            CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "Backdrop blur");
            blur_.captureAndBlur(commandBuffer, frameImage(),
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 extent.width, extent.height,
                                 deviceRadius(b.radius));
          }
          beginMainRenderPass(commandBuffer, /*clear=*/false);
          {
            CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "Segment");
            quads_.drawSegment(commandBuffer, segment);
          }
          break;

        case Boundary::Kind::ContentBegin:
          // The subtree is the source, so it is drawn on its own into a
          // cleared target rather than on top of the frame.
          endMainRenderPass(commandBuffer);
          blur_.beginSceneCapture(commandBuffer);
          quads_.drawSegment(commandBuffer, segment, /*intoSceneTarget=*/true);
          break;

        case Boundary::Kind::ContentEnd:
          blur_.endSceneCapture(commandBuffer);
          {
            CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "Content blur");
            // Already at capture scale — the subtree was drawn into it that
            // way, so the blit that follows is 1:1 rather than a downsample.
            blur_.captureAndBlur(commandBuffer, blur_.sceneImage(),
                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 blur_.captureWidth(), blur_.captureHeight(),
                                 deviceRadius(b.radius));
          }
          beginMainRenderPass(commandBuffer, /*clear=*/false);
          {
            CANVAS_GPU_ZONE(gpuTrace_, commandBuffer, "Segment");
            quads_.drawSegment(commandBuffer, segment);
          }
          break;
        case Boundary::Kind::Spatial3DBegin:
        case Boundary::Kind::Spatial3DEnd:
          break;  // handled above
        }
      }

      endMainRenderPass(commandBuffer);

      // Full-window scissor restored for anything that might follow (the
      // present blit does not need it, but keep the state consistent).
      VkRect2D fullScissor{.offset = {0, 0}, .extent = extent};
      vkCmdSetScissor(commandBuffer, 0, 1, &fullScissor);
    });

  static const bool renderStats = std::getenv("LAVA_RENDER_STATS") != nullptr;
  if (renderStats) {
    const auto &s = quads_.frameStats();
    const auto images = TextureManager::getInstance().cacheStats();
    std::cerr << "LAVA_RENDER_STATS quads=" << quads_.quadCount()
              << " batches=" << quads_.batchCount()
              << " draws=" << s.drawCalls
              << " texture_binds=" << s.textureBinds
              << " unique_texture_samplers=" << s.uniqueTextureSamplers
              << " descriptor_writes=" << s.descriptorWrites
              << " descriptor_pool_growths=" << s.descriptorPoolGrowths
              << " buffer_growths=" << s.bufferGrowths
              << " vertex_bytes=" << s.vertexBytes
              << " index_bytes=" << s.indexBytes
              << " vertex_capacity_bytes=" << s.vertexCapacityBytes
              << " index_capacity_bytes=" << s.indexCapacityBytes
              << " replay_cpu_us=" << s.replayCpuUs
              << " upload_cpu_us=" << s.uploadCpuUs
              << " instances=" << s.instanceCount
              << " instance_bytes=" << s.instanceBytes
              << " instance_capacity_bytes=" << s.instanceCapacityBytes
              << " texture_slot_overflows=" << s.textureSlotOverflows
              << " image_textures=" << images.textures
              << " image_pinned=" << images.pinnedTextures
              << " image_bytes=" << images.imageBytes
              << " image_dormant_bytes=" << images.dormantBytes
              << " image_dormant_budget_bytes=" << images.dormantBudgetBytes
              << " image_atlas_bytes=" << images.atlasBytes
              << " image_atlas_slots=" << images.atlasSlotsUsed
              << " image_atlas_slot_capacity=" << images.atlasSlotsCapacity
              << " image_dormant_slots=" << images.dormantSlots
              << " image_pending_slots=" << images.pendingSlots
              << " image_cache_hits=" << images.cacheHits
              << " image_evictions=" << images.evictions
              << '\n';
  }
}
