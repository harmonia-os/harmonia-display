#pragma once

#include <harmonia/hwc_drm_bridge.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace harmonia::hwc {

class IHwcBackend {
  public:
    virtual ~IHwcBackend() = default;

    virtual hwc_bridge_backend_t Type() const = 0;
    virtual bool Initialize() = 0;
    virtual std::vector<hwc_bridge_display_info_t> GetDisplays() const = 0;
    virtual bool SetPowerMode(uint64_t display_id, bool on) = 0;
    virtual bool PresentDmabuf(uint64_t display_id, int dmabuf_fd, uint32_t width, uint32_t height,
                               uint32_t stride, int acquire_fence_fd, int* out_present_fence_fd) = 0;
};

std::unique_ptr<IHwcBackend> CreateAidlComposerBackend();
std::unique_ptr<IHwcBackend> CreateHidlComposerBackend();

}  // namespace harmonia::hwc
