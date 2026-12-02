#pragma once

#include <memory>

// A real, host-controlled pending sync_file. Optional on systems without
// Vulkan headers/device support; the compositor under test is still GLES2.
class CaptureGpuGate {
  public:
    static std::unique_ptr<CaptureGpuGate> create(int drm_fd);
    ~CaptureGpuGate();
    int fence_fd() const;
    void signal();

  private:
    struct State;
    std::unique_ptr<State> state;
};
