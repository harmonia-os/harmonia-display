#pragma once

#include "backend.h"
#include "drm_device.h"

#include <atomic>
#include <memory>
#include <string>

namespace harmonia::hwc {

class BridgeService {
  public:
    BridgeService() = default;
    ~BridgeService();

    bool Initialize();
    int RunControlLoop();
    void Stop();

    hwc_bridge_status_t GetStatus() const;
    std::vector<hwc_bridge_display_info_t> GetDisplays() const;

  private:
    std::string HandleCommand(const std::string& cmd);

    std::unique_ptr<IHwcBackend> backend_;
    DrmDevice drm_;
    int listen_fd_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> frames_presented_{0};
};

}  // namespace harmonia::hwc
