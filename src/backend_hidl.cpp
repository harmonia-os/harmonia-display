#define LOG_TAG "hwc-drm-bridge"

#include "backend.h"

#include <android-base/logging.h>
#include <android/hardware/graphics/common/1.0/types.h>
#include <android/hardware/graphics/composer/2.1/IComposer.h>
#include <android/hardware/graphics/composer/2.1/IComposerCallback.h>
#include <android/hardware/graphics/composer/2.1/IComposerClient.h>
#include <android/hardware/graphics/composer/2.3/IComposerClient.h>
#include <android/hardware/graphics/composer/2.4/IComposer.h>
#include <android/hardware/graphics/composer/2.4/IComposerCallback.h>
#include <android/hardware/graphics/composer/2.4/IComposerClient.h>
#include <composer-command-buffer/2.1/ComposerCommandBuffer.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

namespace harmonia::hwc {

namespace V1_0 = android::hardware::graphics::common::V1_0;
namespace V2_1 = android::hardware::graphics::composer::V2_1;
namespace V2_3 = android::hardware::graphics::composer::V2_3;
namespace V2_4 = android::hardware::graphics::composer::V2_4;

namespace {

V2_1::IComposerClient::PowerMode ToHidlPowerMode(hwc_bridge_power_mode_t mode) {
    switch (mode) {
        case HWC_BRIDGE_POWER_ON:           return V2_1::IComposerClient::PowerMode::ON;
        case HWC_BRIDGE_POWER_DOZE:         return V2_1::IComposerClient::PowerMode::DOZE;
        case HWC_BRIDGE_POWER_DOZE_SUSPEND: return V2_1::IComposerClient::PowerMode::DOZE_SUSPEND;
        default:                            return V2_1::IComposerClient::PowerMode::OFF;
    }
}

class HidlCommandReader final : public V2_1::CommandReaderBase {
  public:
    bool Parse(int* out_present_fence_fd, bool* out_had_error) {
        if (out_present_fence_fd) *out_present_fence_fd = -1;
        if (out_had_error) *out_had_error = false;

        while (!isEmpty()) {
            V2_1::IComposerClient::Command cmd{};
            uint16_t length = 0;
            if (!beginCommand(&cmd, &length)) {
                return false;
            }
            switch (cmd) {
                case V2_1::IComposerClient::Command::SET_ERROR: {
                    uint32_t loc = read();
                    int32_t err = readSigned();
                    LOG(WARNING) << "hwc-drm-bridge: HIDL FMQ error loc=" << loc << " err=" << err;
                    if (out_had_error) *out_had_error = true;
                    break;
                }
                case V2_1::IComposerClient::Command::SET_PRESENT_FENCE: {
                    int fence = readFence();
                    if (out_present_fence_fd) {
                        if (*out_present_fence_fd >= 0) close(*out_present_fence_fd);
                        *out_present_fence_fd = fence;
                    } else if (fence >= 0) {
                        close(fence);
                    }
                    break;
                }
                case V2_1::IComposerClient::Command::SET_RELEASE_FENCES: {
                    for (uint16_t i = 0; i + 3 <= length; i += 3) {
                        (void)read64();  // layer
                        int fence = readFence();
                        if (fence >= 0) close(fence);
                    }
                    break;
                }
                default:
                    // Advance past unhandled payload words (endCommand validates mDataRead).
                    for (uint16_t i = 0; i < length; ++i) {
                        (void)read();
                    }
                    break;
            }
            endCommand();
        }
        return true;
    }
};

class HidlComposerBackend final : public IHwcBackend {
  public:
    HidlComposerBackend() : writer_(1024) {}

    hwc_bridge_backend_t Type() const override { return HWC_BRIDGE_BACKEND_HIDL_COMPOSER2; }

    bool Initialize(uint32_t wait_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
        for (;;) {
            if (TryConnect24() || TryConnect21()) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                LOG(INFO) << "hwc-drm-bridge: HIDL composer@2.x service not registered";
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    std::vector<hwc_bridge_display_info_t> GetDisplays() const override {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<hwc_bridge_display_info_t> out;
        out.reserve(displays_.size());
        for (const auto& [_, info] : displays_) {
            out.push_back(info);
        }
        return out;
    }

    std::vector<hwc_bridge_mode_info_t> GetDisplayModes(uint64_t display_id) const override {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = modes_.find(display_id);
        if (it == modes_.end()) return {};
        return it->second;
    }

    bool SetPowerMode(uint64_t display_id, hwc_bridge_power_mode_t mode) override {
        if (client21_ == nullptr) return false;
        auto ret = client21_->setPowerMode(display_id, ToHidlPowerMode(mode));
        if (!ret.isOk() || static_cast<V2_1::Error>(ret) != V2_1::Error::NONE) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = displays_.find(display_id);
        if (it != displays_.end()) {
            it->second.power_mode = mode;
            it->second.power_on = (mode == HWC_BRIDGE_POWER_ON || mode == HWC_BRIDGE_POWER_DOZE);
        }
        return true;
    }

    bool SetActiveConfig(uint64_t display_id, int32_t config_id) override {
        if (client21_ == nullptr) return false;
        auto ret = client21_->setActiveConfig(display_id, static_cast<V2_1::Config>(config_id));
        if (!ret.isOk() || static_cast<V2_1::Error>(ret) != V2_1::Error::NONE) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = displays_.find(display_id);
        auto mit = modes_.find(display_id);
        if (it != displays_.end() && mit != modes_.end()) {
            it->second.active_config = config_id;
            for (const auto& m : mit->second) {
                if (m.config_id == config_id) {
                    it->second.width = m.width;
                    it->second.height = m.height;
                    it->second.refresh_mhz = m.refresh_mhz;
                    it->second.dpi_x = m.dpi_x;
                    it->second.dpi_y = m.dpi_y;
                    break;
                }
            }
        }
        return true;
    }

    bool SetBrightness(uint64_t display_id, float brightness) override {
        if (client23_ == nullptr) return false;
        float clamped = std::clamp(brightness, 0.0f, 1.0f);
        auto ret = client23_->setDisplayBrightness(display_id, clamped);
        if (!ret.isOk() || static_cast<V2_1::Error>(ret) != V2_1::Error::NONE) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = displays_.find(display_id);
        if (it != displays_.end()) {
            it->second.brightness = clamped;
        }
        return true;
    }

    bool SetVsyncEnabled(uint64_t display_id, bool enabled) override {
        if (client21_ == nullptr) return false;
        auto mode = enabled ? V2_1::IComposerClient::Vsync::ENABLE
                            : V2_1::IComposerClient::Vsync::DISABLE;
        auto ret = client21_->setVsyncEnabled(display_id, mode);
        if (!ret.isOk() || static_cast<V2_1::Error>(ret) != V2_1::Error::NONE) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = displays_.find(display_id);
        if (it != displays_.end()) {
            it->second.vsync_enabled = enabled;
        }
        return true;
    }

    bool SetClientTargetSlotCount(uint64_t display_id, uint32_t count) override {
        if (client21_ == nullptr) return false;
        auto ret = client21_->setClientTargetSlotCount(display_id, count);
        return ret.isOk() && static_cast<V2_1::Error>(ret) == V2_1::Error::NONE;
    }

    bool WaitForVsync(uint64_t display_id, uint32_t timeout_ms) override {
        std::unique_lock<std::mutex> lock(mu_);
        uint64_t seq = vsync_seq_[display_id];
        return vsync_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                  [&] { return vsync_seq_[display_id] != seq; });
    }

    bool PresentBuffer(uint64_t display_id, uint32_t slot, buffer_handle_t handle, uint32_t width,
                       uint32_t height, int acquire_fence_fd, int* out_present_fence_fd) override {
        if (out_present_fence_fd) *out_present_fence_fd = -1;
        if (client21_ == nullptr || handle == nullptr) return false;

        std::lock_guard<std::mutex> cmd_lock(cmd_mu_);
        writer_.reset();
        writer_.selectDisplay(display_id);
        std::vector<V2_1::IComposerClient::Rect> damage = {
                {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)},
        };
        int dup_fence = (acquire_fence_fd >= 0) ? dup(acquire_fence_fd) : -1;
        writer_.setClientTarget(slot, handle, dup_fence, V1_0::Dataspace::UNKNOWN, damage);
        writer_.validateDisplay();
        writer_.acceptDisplayChanges();
        writer_.presentDisplay();

        bool queue_changed = false;
        uint32_t cmd_len = 0;
        android::hardware::hidl_vec<android::hardware::hidl_handle> cmd_handles;
        if (!writer_.writeQueue(&queue_changed, &cmd_len, &cmd_handles)) {
            writer_.reset();
            return false;
        }

        if (queue_changed) {
            auto* desc = writer_.getMQDescriptor();
            if (!desc) return false;
            auto ret = client21_->setInputCommandQueue(*desc);
            if (!ret.isOk() || static_cast<V2_1::Error>(ret) != V2_1::Error::NONE) {
                writer_.reset();
                return false;
            }
        }

        V2_1::Error exec_err = V2_1::Error::NONE;
        bool out_changed = false;
        uint32_t out_len = 0;
        android::hardware::hidl_vec<android::hardware::hidl_handle> out_handles;
        auto exec_ret = client21_->executeCommands(
                cmd_len, cmd_handles,
                [&](V2_1::Error e, bool changed, uint32_t len,
                    const android::hardware::hidl_vec<android::hardware::hidl_handle>& handles) {
                    exec_err = e;
                    out_changed = changed;
                    out_len = len;
                    out_handles = handles;
                });
        writer_.reset();
        if (!exec_ret.isOk() || exec_err != V2_1::Error::NONE) {
            LOG(WARNING) << "hwc-drm-bridge: HIDL executeCommands failed";
            return false;
        }

        if (out_changed) {
            V2_1::Error qerr = V2_1::Error::NONE;
            auto qret = client21_->getOutputCommandQueue(
                    [&](V2_1::Error e,
                        const android::hardware::MQDescriptorSync<uint32_t>& desc) {
                        qerr = e;
                        if (e == V2_1::Error::NONE) {
                            reader_.setMQDescriptor(desc);
                        }
                    });
            if (!qret.isOk() || qerr != V2_1::Error::NONE) {
                return false;
            }
        }

        bool had_error = false;
        if (out_len > 0) {
            if (!reader_.readQueue(out_len, out_handles)) {
                return false;
            }
            reader_.Parse(out_present_fence_fd, &had_error);
            reader_.reset();
        }
        return !had_error;
    }

  private:
    bool TryConnect24() {
        composer24_ = V2_4::IComposer::tryGetService("default");
        if (composer24_ == nullptr) return false;
        V2_4::Error err = V2_4::Error::NONE;
        auto ret = composer24_->createClient_2_4(
                [&](V2_4::Error e, const android::sp<V2_4::IComposerClient>& c) {
                    err = e;
                    client24_ = c;
                });
        if (ret.isOk() && err == V2_4::Error::NONE && client24_ != nullptr) {
            client23_ = client24_;
            client21_ = client24_;
            callback24_ = new Callback24(this);
            client24_->registerCallback_2_4(callback24_);
            LOG(INFO) << "hwc-drm-bridge: connected to HIDL composer@2.4 (FMQ ready)";
            return true;
        }
        composer24_.clear();
        client24_.clear();
        return false;
    }

    bool TryConnect21() {
        composer21_ = V2_1::IComposer::tryGetService("default");
        if (composer21_ == nullptr) return false;
        V2_1::Error err = V2_1::Error::NONE;
        auto ret = composer21_->createClient(
                [&](V2_1::Error e, const android::sp<V2_1::IComposerClient>& c) {
                    err = e;
                    client21_ = c;
                });
        if (ret.isOk() && err == V2_1::Error::NONE && client21_ != nullptr) {
            client23_ = V2_3::IComposerClient::castFrom(client21_);
            callback21_ = new Callback21(this);
            client21_->registerCallback(callback21_);
            LOG(INFO) << "hwc-drm-bridge: connected to HIDL composer@2.1"
                      << (client23_ != nullptr ? " (+2.3 brightness)" : "") << " (FMQ ready)";
            return true;
        }
        composer21_.clear();
        client21_.clear();
        return false;
    }

    class Callback21 final : public V2_1::IComposerCallback {
      public:
        explicit Callback21(HidlComposerBackend* owner) : owner_(owner) {}

        android::hardware::Return<void> onHotplug(V2_1::Display display,
                                                  Connection connected) override {
            owner_->HandleHotplug(display, connected == Connection::CONNECTED);
            return android::hardware::Void();
        }

        android::hardware::Return<void> onRefresh(V2_1::Display display) override {
            owner_->NotifyVsync(display, false);
            return android::hardware::Void();
        }

        android::hardware::Return<void> onVsync(V2_1::Display display,
                                                int64_t /*timestamp*/) override {
            owner_->NotifyVsync(display, true);
            return android::hardware::Void();
        }

      private:
        HidlComposerBackend* owner_;
    };

    class Callback24 final : public V2_4::IComposerCallback {
      public:
        explicit Callback24(HidlComposerBackend* owner) : owner_(owner) {}

        android::hardware::Return<void> onHotplug(V2_1::Display display,
                                                  Connection connected) override {
            owner_->HandleHotplug(display, connected == Connection::CONNECTED);
            return android::hardware::Void();
        }

        android::hardware::Return<void> onRefresh(V2_1::Display display) override {
            owner_->NotifyVsync(display, false);
            return android::hardware::Void();
        }

        android::hardware::Return<void> onVsync(V2_1::Display display,
                                                int64_t /*timestamp*/) override {
            owner_->NotifyVsync(display, true);
            return android::hardware::Void();
        }

        android::hardware::Return<void> onVsync_2_4(V2_1::Display display, int64_t /*timestamp*/,
                                                    V2_4::VsyncPeriodNanos /*period*/) override {
            owner_->NotifyVsync(display, true);
            return android::hardware::Void();
        }

        android::hardware::Return<void> onVsyncPeriodTimingChanged(
                V2_1::Display /*display*/,
                const V2_4::VsyncPeriodChangeTimeline& /*timeline*/) override {
            return android::hardware::Void();
        }

        android::hardware::Return<void> onSeamlessPossible(V2_1::Display /*display*/) override {
            return android::hardware::Void();
        }

      private:
        HidlComposerBackend* owner_;
    };

    void NotifyVsync(uint64_t display_id, bool count_vsync) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            vsync_seq_[display_id]++;
            if (count_vsync) {
                auto it = displays_.find(display_id);
                if (it != displays_.end()) {
                    it->second.vsync_count++;
                }
            }
        }
        vsync_cv_.notify_all();
    }

    hwc_bridge_mode_info_t QueryMode(uint64_t display_id, V2_1::Config cfg) {
        hwc_bridge_mode_info_t m{};
        m.config_id = static_cast<int32_t>(cfg);
        auto query_attr = [&](V2_1::IComposerClient::Attribute attr) -> int32_t {
            int32_t v = 0;
            client21_->getDisplayAttribute(display_id, cfg, attr,
                                           [&](V2_1::Error e, int32_t out) {
                                               if (e == V2_1::Error::NONE) v = out;
                                           });
            return v;
        };
        m.width = static_cast<uint32_t>(query_attr(V2_1::IComposerClient::Attribute::WIDTH));
        m.height = static_cast<uint32_t>(query_attr(V2_1::IComposerClient::Attribute::HEIGHT));
        int32_t period = query_attr(V2_1::IComposerClient::Attribute::VSYNC_PERIOD);
        if (period > 0) {
            m.refresh_mhz =
                    static_cast<uint32_t>(1000000000000ULL / static_cast<uint64_t>(period));
        }
        m.dpi_x = static_cast<uint32_t>(query_attr(V2_1::IComposerClient::Attribute::DPI_X));
        m.dpi_y = static_cast<uint32_t>(query_attr(V2_1::IComposerClient::Attribute::DPI_Y));
        return m;
    }

    void HandleHotplug(uint64_t display_id, bool connected) {
        if (!connected) {
            std::lock_guard<std::mutex> lock(mu_);
            displays_.erase(display_id);
            modes_.erase(display_id);
            vsync_seq_.erase(display_id);
            return;
        }

        hwc_bridge_display_info_t info{};
        info.id = display_id;
        info.connected = true;
        info.brightness = -1.0f;
        std::snprintf(info.name, sizeof(info.name), "hwc2-display-%llu",
                      static_cast<unsigned long long>(display_id));

        std::vector<hwc_bridge_mode_info_t> mode_list;
        if (client21_ != nullptr) {
            client21_->getDisplayName(display_id,
                                      [&](V2_1::Error e, const android::hardware::hidl_string& s) {
                                          if (e == V2_1::Error::NONE && !s.empty()) {
                                              std::snprintf(info.name, sizeof(info.name), "%s",
                                                            s.c_str());
                                          }
                                      });

            client21_->getDisplayConfigs(
                    display_id,
                    [&](V2_1::Error e, const android::hardware::hidl_vec<V2_1::Config>& cfgs) {
                        if (e == V2_1::Error::NONE) {
                            for (V2_1::Config c : cfgs) {
                                mode_list.push_back(QueryMode(display_id, c));
                            }
                        }
                    });

            V2_1::Config cfg = 0;
            V2_1::Error err = V2_1::Error::NONE;
            client21_->getActiveConfig(display_id, [&](V2_1::Error e, V2_1::Config c) {
                err = e;
                cfg = c;
            });
            if (err == V2_1::Error::NONE) {
                info.active_config = static_cast<int32_t>(cfg);
                auto active = QueryMode(display_id, cfg);
                info.width = active.width;
                info.height = active.height;
                info.refresh_mhz = active.refresh_mhz;
                info.dpi_x = active.dpi_x;
                info.dpi_y = active.dpi_y;
            }
            info.mode_count = static_cast<uint32_t>(mode_list.size());
        }

        std::lock_guard<std::mutex> lock(mu_);
        displays_[display_id] = info;
        modes_[display_id] = std::move(mode_list);
    }

    android::sp<V2_4::IComposer> composer24_;
    android::sp<V2_4::IComposerClient> client24_;
    android::sp<V2_3::IComposerClient> client23_;
    android::sp<V2_1::IComposer> composer21_;
    android::sp<V2_1::IComposerClient> client21_;
    android::sp<Callback24> callback24_;
    android::sp<Callback21> callback21_;

    std::mutex cmd_mu_;
    V2_1::CommandWriterBase writer_;
    HidlCommandReader reader_;

    mutable std::mutex mu_;
    std::condition_variable vsync_cv_;
    std::map<uint64_t, hwc_bridge_display_info_t> displays_;
    std::map<uint64_t, std::vector<hwc_bridge_mode_info_t>> modes_;
    std::map<uint64_t, uint64_t> vsync_seq_;
};

}  // namespace

std::unique_ptr<IHwcBackend> CreateHidlComposerBackend() {
    return std::make_unique<HidlComposerBackend>();
}

}  // namespace harmonia::hwc
