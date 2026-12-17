#pragma once

#include "backend.h"
#include "drm_device.h"
#include "gralloc_pool.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace harmonia::hwc {

struct BridgeOptions {
    std::string socket_path;
    uint32_t wait_hwc_ms = 0;
    bool auto_pump = false;
};

class BridgeService {
  public:
    BridgeService() = default;
    ~BridgeService();

    bool Initialize(const BridgeOptions& opts = {});
    int RunControlLoop();
    void RequestStop();
    void Stop();

    hwc_bridge_status_t GetStatus() const;
    std::vector<hwc_bridge_display_info_t> GetDisplays() const;

    bool StartPump();
    void StopPump();

  private:
    bool BindControlSocket(const std::string& requested);
    bool EnsureDisplayReady(uint64_t display_id, uint32_t* out_w, uint32_t* out_h);
    bool ResolvePrimaryDisplay(uint64_t* out_id) const;
    void PumpLoop();
    std::string HandleCommand(const std::string& cmd);

    std::unique_ptr<IHwcBackend> backend_;
    DrmDevice drm_;
    GrallocPool gralloc_;

    std::string socket_path_;
    int listen_fd_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<bool> pump_running_{false};
    std::atomic<uint64_t> frames_presented_{0};

    std::mutex present_mu_;
    std::mutex pump_mu_;
    std::thread pump_thread_;
    uint64_t slot_count_display_id_ = UINT64_MAX;
};

}  // namespace harmonia::hwc
