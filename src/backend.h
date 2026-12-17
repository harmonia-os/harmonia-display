#pragma once

#include <cutils/native_handle.h>
#include <harmonia/hwc_drm_bridge.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace harmonia::hwc {

class IHwcBackend {
  public:
    virtual ~IHwcBackend() = default;

    virtual hwc_bridge_backend_t Type() const = 0;
    virtual bool Initialize(uint32_t wait_ms) = 0;
    virtual std::vector<hwc_bridge_display_info_t> GetDisplays() const = 0;
    virtual std::vector<hwc_bridge_mode_info_t> GetDisplayModes(uint64_t display_id) const = 0;

    virtual bool SetPowerMode(uint64_t display_id, hwc_bridge_power_mode_t mode) = 0;
    virtual bool SetActiveConfig(uint64_t display_id, int32_t config_id) = 0;
    virtual bool SetBrightness(uint64_t display_id, float brightness) = 0;
    virtual bool SetVsyncEnabled(uint64_t display_id, bool enabled) = 0;
    virtual bool SetClientTargetSlotCount(uint64_t display_id, uint32_t count) = 0;

    virtual bool WaitForVsync(uint64_t display_id, uint32_t timeout_ms) = 0;
    virtual bool PresentBuffer(uint64_t display_id, uint32_t slot, buffer_handle_t handle,
                               uint32_t width, uint32_t height, int acquire_fence_fd,
                               int* out_present_fence_fd) = 0;
};

std::unique_ptr<IHwcBackend> CreateAidlComposerBackend();
std::unique_ptr<IHwcBackend> CreateHidlComposerBackend();

}  // namespace harmonia::hwc
