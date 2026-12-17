#pragma once

#include <harmonia/hwc_drm_bridge.h>

#include <cstdint>
#include <string>
#include <vector>

namespace harmonia::hwc {

class DrmDevice {
  public:
    DrmDevice() = default;
    ~DrmDevice();

    DrmDevice(const DrmDevice&) = delete;
    DrmDevice& operator=(const DrmDevice&) = delete;

    bool OpenBestCard();
    void Close();

    bool IsOpen() const { return fd_ >= 0; }
    bool HasAtomic() const { return atomic_supported_; }
    bool HasWriteback() const { return writeback_connector_id_ != 0; }
    uint32_t WritebackConnectorId() const { return writeback_connector_id_; }
    const std::string& NodePath() const { return node_path_; }
    const std::string& DriverName() const { return driver_name_; }
    const std::vector<hwc_bridge_display_info_t>& Displays() const { return displays_; }

    // Non-master read-only capture of the active CRTC scanout framebuffer via PRIME DMA-BUF.
    // Works alongside a Wayland compositor (Sway/wlroots) when running with CAP_SYS_ADMIN.
    bool CaptureActiveScanout(std::vector<uint8_t>* out_pixels, uint32_t* out_width,
                              uint32_t* out_height, uint32_t* out_stride_bytes, bool* out_swap_rb,
                              uint32_t* out_fb_id);

  private:
    struct ProbeResult {
        int fd = -1;
        bool atomic = false;
        bool wb_cap = false;
        uint32_t wb_conn_id = 0;
        std::string node_path;
        std::string driver_name;
        std::vector<uint32_t> crtcs;
        std::vector<hwc_bridge_display_info_t> displays;
    };

    bool ProbeCard(const std::string& path, ProbeResult* out);
    void Adopt(ProbeResult&& res);

    int fd_ = -1;
    bool atomic_supported_ = false;
    uint32_t writeback_connector_id_ = 0;
    std::string node_path_;
    std::string driver_name_;
    std::vector<uint32_t> crtcs_;
    std::vector<hwc_bridge_display_info_t> displays_;
};

}  // namespace harmonia::hwc
