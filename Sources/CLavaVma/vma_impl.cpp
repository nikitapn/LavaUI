// The one VMA implementation in the Forge engine, shared by CLavaForgeRender
// and CLavaForgeCMS: CMS allocates from the renderer's VmaAllocator, and two
// copies of the amalgamation in one binary would clash.
// Kept separate so the amalgamation compiles once and stays isolated.

#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0

#include <vulkan/vulkan.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-private-field"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif

#include "vk_mem_alloc.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
