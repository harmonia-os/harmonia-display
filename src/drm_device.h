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

  private:
    bool TryOpen(const std::string& path);
    void ProbeResources();

    int fd_ = -1;
    bool atomic_supported_ = false;
    uint32_t writeback_connector_id_ = 0;
    std::string node_path_;
    std::string driver_name_;
    std::vector<hwc_bridge_display_info_t> displays_;
};

}  // namespace harmonia::hwc
