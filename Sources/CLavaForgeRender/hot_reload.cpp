// Shader hot reload: an inotify watch on the GLSL, glslangValidator, and
// pipelines swapped only when every changed shader compiled.

#include "renderer_internal.hpp"

namespace lf {

std::string defaultShaderDir() {
  if (const char *env = std::getenv("LAVA_FORGE_SHADERS")) {
    if (env[0] == '\0' || std::strcmp(env, "0") == 0) return {};
    return env;
  }
  std::string here = __FILE__;
  const size_t slash = here.rfind('/');
  if (slash == std::string::npos) return {};
  return here.substr(0, slash) + "/shaders";
}

bool compileShaderToSpv(const std::string &path, std::vector<uint32_t> &outSpv,
                        std::string &outError) {
  char tmpTemplate[] = "/tmp/lavaforge-spv-XXXXXX";
  int tmpFd = mkstemp(tmpTemplate);
  if (tmpFd < 0) {
    outError = "mkstemp failed";
    return false;
  }
  close(tmpFd);

  int pipefd[2] = {-1, -1};
  if (pipe2(pipefd, O_CLOEXEC) != 0) {
    unlink(tmpTemplate);
    outError = "pipe2 failed";
    return false;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    unlink(tmpTemplate);
    outError = "fork failed";
    return false;
  }
  if (pid == 0) {
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[0]);
    close(pipefd[1]);
    char *const argv[] = {
      const_cast<char *>("glslangValidator"),
      const_cast<char *>("--target-env"),
      const_cast<char *>("vulkan1.2"),
      const_cast<char *>("-V"),
      const_cast<char *>("-o"),
      tmpTemplate,
      const_cast<char *>(path.c_str()),
      nullptr,
    };
    execvp("glslangValidator", argv);
    const char msg[] = "failed to exec glslangValidator\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(127);
  }

  close(pipefd[1]);
  std::string output;
  char buf[1024];
  for (;;) {
    ssize_t n = read(pipefd[0], buf, sizeof(buf));
    if (n > 0) {
      output.append(buf, size_t(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  close(pipefd[0]);

  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    unlink(tmpTemplate);
    outError = output.empty() ? "glslangValidator failed" : output;
    return false;
  }

  FILE *f = fopen(tmpTemplate, "rb");
  if (!f) {
    unlink(tmpTemplate);
    outError = "failed to open compiled SPIR-V";
    return false;
  }
  fseek(f, 0, SEEK_END);
  long bytes = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (bytes <= 0 || (bytes % 4) != 0) {
    fclose(f);
    unlink(tmpTemplate);
    outError = "invalid SPIR-V size";
    return false;
  }
  outSpv.resize(size_t(bytes) / 4);
  const size_t readCount = fread(outSpv.data(), 1, size_t(bytes), f);
  fclose(f);
  unlink(tmpTemplate);
  if (readCount != size_t(bytes)) {
    outSpv.clear();
    outError = "short read on compiled SPIR-V";
    return false;
  }
  return true;
}

}  // namespace lf

bool LFRenderer::watchShaders(const char *dir) {
  if (inotifyFd >= 0) {
    close(inotifyFd);
    inotifyFd = -1;
    shaderWatch = -1;
  }
  shaderDir.clear();
  if (!dir || dir[0] == '\0') return false;
  struct stat st{};
  if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (fd < 0) return false;
  constexpr uint32_t kMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE;
  int wd = inotify_add_watch(fd, dir, kMask);
  if (wd < 0) {
    close(fd);
    return false;
  }
  inotifyFd = fd;
  shaderWatch = wd;
  shaderDir = dir;
  fprintf(stderr, "LavaForgeRender: watching shaders in %s\n", dir);
  return true;
}

int LFRenderer::pollShaders() {
  if (inotifyFd < 0 || gpu.device == VK_NULL_HANDLE) return 0;
  std::set<std::string> changed;
  alignas(inotify_event) char buf[4096];
  for (;;) {
    ssize_t n = read(inotifyFd, buf, sizeof(buf));
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      break;
    }
    ssize_t offset = 0;
    while (offset < n) {
      const auto *ev = reinterpret_cast<const inotify_event *>(buf + offset);
      if (ev->len > 0 && ev->name[0] != '\0') {
        changed.emplace(ev->name);
      }
      offset += ssize_t(sizeof(inotify_event) + ev->len);
    }
  }
  if (changed.empty()) return 0;
  // Includes: whatever includes a changed file is changed too.
  if (changed.count("rt_shadow.glsl")) {
    changed.emplace("mesh_rt.frag");
    changed.emplace("shadow_rt.frag");
    changed.emplace("glass_rt.frag");
  }
  if (changed.count("glass_body.glsl")) {
    changed.emplace("glass.frag");
    changed.emplace("glass_rt.frag");
  }

  int reloaded = 0;

  // 1. Graphics shaders (7 stages -> 6 pipelines, swapped atomically).
  bool anyGraphics = false;
  for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
    if (changed.count(kGraphicsShaders[i].file)) {
      anyGraphics = true;
      break;
    }
  }
  if (anyGraphics) {
    std::vector<uint32_t> candidate[kGraphicsShaderCount];
    for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
      candidate[i] = graphicsSpv[i];
    }
    bool compiledAll = true;
    for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
      if (!changed.count(kGraphicsShaders[i].file)) continue;
      std::string err;
      const std::string path = shaderDir + "/" + kGraphicsShaders[i].file;
      if (!compileShaderToSpv(path, candidate[i], err)) {
        fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                kGraphicsShaders[i].file, err.c_str());
        compiledAll = false;
      }
    }
    if (compiledAll) {
      VkPipeline made[kGraphicsPipelines] = {};
      char err[256] = {};
      if (buildGraphicsPipelines(candidate, made, err, sizeof(err))) {
        vkDeviceWaitIdle(gpu.device);
        for (size_t i = 0; i < kGraphicsShaderCount; ++i) {
          graphicsSpv[i] = std::move(candidate[i]);
        }
        for (VkPipeline p : {pipeline, blendPipeline, glassPipeline,
                             copyPipeline, linePipeline, overlayTriPipeline,
                             bloomDownPipeline, bloomUpPipeline,
                             tonemapPipeline, shadowPipeline, wirePipeline}) {
          if (p) vkDestroyPipeline(gpu.device, p, nullptr);
        }
        pipeline = made[0];
        blendPipeline = made[1];
        glassPipeline = made[2];
        copyPipeline = made[3];
        linePipeline = made[4];
        overlayTriPipeline = made[5];
        bloomDownPipeline = made[6];
        bloomUpPipeline = made[7];
        tonemapPipeline = made[8];
        shadowPipeline = made[9];
        wirePipeline = made[10];
        reloaded += 10;
        fprintf(stderr, "LavaForgeRender: hot-reloaded graphics pipelines\n");
      } else {
        fprintf(stderr, "LavaForgeRender: graphics pipeline rebuild failed: %s\n",
                err);
      }
    }
  }

  // 1b. The shadow denoiser's passes: their own fragment shaders, and the
  //     vertex shaders they share with the scene (already reloaded above).
  static constexpr const char *kShadowFiles[3] = {
    "shadow_rt.frag", "shadow_temporal.frag", "shadow_filter.frag"};
  bool anyShadow = changed.count("mesh.vert") || changed.count("fullscreen.vert");
  for (const char *file : kShadowFiles) anyShadow = anyShadow || changed.count(file);
  if (anyShadow && shadows.built()) {
    std::vector<uint32_t> candidate[3] = {shadows.spv[0], shadows.spv[1], shadows.spv[2]};
    bool compiledAll = true;
    for (size_t i = 0; i < 3; ++i) {
      if (!changed.count(kShadowFiles[i])) continue;
      std::string err;
      if (!compileShaderToSpv(shaderDir + "/" + kShadowFiles[i], candidate[i], err)) {
        fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                kShadowFiles[i], err.c_str());
        compiledAll = false;
      }
    }
    VkPipeline made[3] = {};
    char err[256] = {};
    if (compiledAll && shadows.buildPipelines(graphicsSpv, candidate, made, err, sizeof err)) {
      vkDeviceWaitIdle(gpu.device);
      for (size_t i = 0; i < 3; ++i) shadows.spv[i] = std::move(candidate[i]);
      for (VkPipeline p : {shadows.visPipeline, shadows.temporalPipeline,
                           shadows.filterPipeline}) {
        vkDestroyPipeline(gpu.device, p, nullptr);
      }
      shadows.visPipeline = made[0];
      shadows.temporalPipeline = made[1];
      shadows.filterPipeline = made[2];
      reloaded += 3;
      fprintf(stderr, "LavaForgeRender: hot-reloaded shadow denoise pipelines\n");
    } else if (compiledAll) {
      fprintf(stderr, "LavaForgeRender: shadow denoise rebuild failed: %s\n", err);
    }
  }

  // 2. Compute shaders (volume_common.glsl triggers an atomic rebuild of all
  //    19 compute passes; a single .comp file rebuilds just that pass).
  const auto &computes = computeShaders();
  if (changed.count("volume_common.glsl")) {
    std::vector<VkPipeline> made(computes.size(), VK_NULL_HANDLE);
    bool allOk = true;
    for (size_t i = 0; i < computes.size(); ++i) {
      std::vector<uint32_t> spv;
      std::string err;
      const std::string path = shaderDir + "/" + computes[i].file;
      if (!compileShaderToSpv(path, spv, err)) {
        fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                computes[i].file, err.c_str());
        allOk = false;
        break;
      }
      if (!createComputePipeline(spv.data(), spv.size() * 4, made[i])) {
        fprintf(stderr, "LavaForgeRender: compute pipeline rebuild failed (%s)\n",
                computes[i].file);
        allOk = false;
        break;
      }
    }
    if (allOk) {
      vkDeviceWaitIdle(gpu.device);
      for (size_t i = 0; i < computes.size(); ++i) {
        VkPipeline &slot = this->*computes[i].pipeline;
        if (slot) vkDestroyPipeline(gpu.device, slot, nullptr);
        slot = made[i];
      }
      reloaded += int(computes.size());
      fprintf(stderr,
              "LavaForgeRender: hot-reloaded volume_common.glsl (%zu compute pipelines)\n",
              computes.size());
    } else {
      for (VkPipeline p : made) {
        if (p) vkDestroyPipeline(gpu.device, p, nullptr);
      }
    }
  } else {
    for (const ComputeShaderDesc &desc : computes) {
      if (!changed.count(desc.file)) continue;
      std::vector<uint32_t> spv;
      std::string err;
      const std::string path = shaderDir + "/" + desc.file;
      if (!compileShaderToSpv(path, spv, err)) {
        fprintf(stderr, "LavaForgeRender: shader compile failed (%s):\n%s\n",
                desc.file, err.c_str());
        continue;
      }
      VkPipeline made = VK_NULL_HANDLE;
      if (!createComputePipeline(spv.data(), spv.size() * 4, made)) {
        fprintf(stderr, "LavaForgeRender: compute pipeline rebuild failed (%s)\n",
                desc.file);
        continue;
      }
      vkDeviceWaitIdle(gpu.device);
      VkPipeline &slot = this->*desc.pipeline;
      if (slot) vkDestroyPipeline(gpu.device, slot, nullptr);
      slot = made;
      reloaded += 1;
      fprintf(stderr, "LavaForgeRender: hot-reloaded %s\n", desc.file);
    }
  }

  return reloaded;
}
