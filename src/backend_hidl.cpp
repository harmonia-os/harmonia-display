#include "backend.h"

#include <android-base/logging.h>
#include <android/hardware/graphics/composer/2.1/IComposer.h>
#include <android/hardware/graphics/composer/2.1/IComposerCallback.h>
#include <android/hardware/graphics/composer/2.1/IComposerClient.h>
#include <android/hardware/graphics/composer/2.4/IComposer.h>
#include <android/hardware/graphics/composer/2.4/IComposerCallback.h>
#include <android/hardware/graphics/composer/2.4/IComposerClient.h>

#include <cstdio>
#include <map>
#include <mutex>

namespace harmonia::hwc {

namespace V2_1 = android::hardware::graphics::composer::V2_1;
namespace V2_4 = android::hardware::graphics::composer::V2_4;

namespace {

class HidlComposerBackend final : public IHwcBackend {
  public:
    hwc_bridge_backend_t Type() const override { return HWC_BRIDGE_BACKEND_HIDL_COMPOSER2; }

    bool Initialize() override {
        // Probe HIDL 2.4 first, then fall back to 2.1 (both non-blocking tryGetService).
        composer24_ = V2_4::IComposer::tryGetService("default");
        if (composer24_ != nullptr) {
            V2_4::Error err = V2_4::Error::NONE;
            auto ret = composer24_->createClient_2_4(
                    [&](V2_4::Error e, const android::sp<V2_4::IComposerClient>& c) {
                        err = e;
                        client24_ = c;
                    });
            if (ret.isOk() && err == V2_4::Error::NONE && client24_ != nullptr) {
                client21_ = client24_;
                callback24_ = new Callback24(this);
                client24_->registerCallback_2_4(callback24_);
                LOG(INFO) << "hwc-drm-bridge: connected to HIDL composer@2.4";
                return true;
            }
            composer24_.clear();
            client24_.clear();
        }

        composer21_ = V2_1::IComposer::tryGetService("default");
        if (composer21_ != nullptr) {
            V2_1::Error err = V2_1::Error::NONE;
            auto ret = composer21_->createClient(
                    [&](V2_1::Error e, const android::sp<V2_1::IComposerClient>& c) {
                        err = e;
                        client21_ = c;
                    });
            if (ret.isOk() && err == V2_1::Error::NONE && client21_ != nullptr) {
                callback21_ = new Callback21(this);
                client21_->registerCallback(callback21_);
                LOG(INFO) << "hwc-drm-bridge: connected to HIDL composer@2.1";
                return true;
            }
            composer21_.clear();
            client21_.clear();
        }

        LOG(INFO) << "hwc-drm-bridge: HIDL composer@2.x service not registered";
        return false;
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

    bool SetPowerMode(uint64_t display_id, bool on) override {
        if (client21_ == nullptr) return false;
        auto mode = on ? V2_1::IComposerClient::PowerMode::ON
                       : V2_1::IComposerClient::PowerMode::OFF;
        auto ret = client21_->setPowerMode(display_id, mode);
        if (!ret.isOk() || static_cast<V2_1::Error>(ret) != V2_1::Error::NONE) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = displays_.find(display_id);
        if (it != displays_.end()) {
            it->second.power_on = on;
        }
        return true;
    }

    bool PresentDmabuf(uint64_t /*display_id*/, int /*dmabuf_fd*/, uint32_t /*width*/,
                       uint32_t /*height*/, uint32_t /*stride*/, int /*acquire_fence_fd*/,
                       int* out_present_fence_fd) override {
        if (out_present_fence_fd) *out_present_fence_fd = -1;
        // HIDL 2.x command queue (FMQ) submission is wired when a vendor HWC 2.x HAL is active.
        return client21_ != nullptr;
    }

  private:
    class Callback21 final : public V2_1::IComposerCallback {
      public:
        explicit Callback21(HidlComposerBackend* owner) : owner_(owner) {}

        android::hardware::Return<void> onHotplug(V2_1::Display display,
                                                  Connection connected) override {
            owner_->HandleHotplug(display, connected == Connection::CONNECTED);
            return android::hardware::Void();
        }

        android::hardware::Return<void> onRefresh(V2_1::Display /*display*/) override {
            return android::hardware::Void();
        }

        android::hardware::Return<void> onVsync(V2_1::Display /*display*/,
                                                int64_t /*timestamp*/) override {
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

        android::hardware::Return<void> onRefresh(V2_1::Display /*display*/) override {
            return android::hardware::Void();
        }

        android::hardware::Return<void> onVsync(V2_1::Display /*display*/,
                                                int64_t /*timestamp*/) override {
            return android::hardware::Void();
        }

        android::hardware::Return<void> onVsync_2_4(V2_1::Display /*display*/,
                                                    int64_t /*timestamp*/,
                                                    V2_4::VsyncPeriodNanos /*period*/) override {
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

    void HandleHotplug(uint64_t display_id, bool connected) {
        if (!connected) {
            std::lock_guard<std::mutex> lock(mu_);
            displays_.erase(display_id);
            return;
        }

        hwc_bridge_display_info_t info{};
        info.id = display_id;
        info.connected = true;
        std::snprintf(info.name, sizeof(info.name), "hwc2-display-%llu",
                      static_cast<unsigned long long>(display_id));

        if (client21_ != nullptr) {
            V2_1::Config cfg = 0;
            V2_1::Error err = V2_1::Error::NONE;
            client21_->getActiveConfig(display_id, [&](V2_1::Error e, V2_1::Config c) {
                err = e;
                cfg = c;
            });
            if (err == V2_1::Error::NONE) {
                auto query_attr = [&](V2_1::IComposerClient::Attribute attr) -> int32_t {
                    int32_t v = 0;
                    client21_->getDisplayAttribute(display_id, cfg, attr,
                                                   [&](V2_1::Error e, int32_t out) {
                                                       if (e == V2_1::Error::NONE) v = out;
                                                   });
                    return v;
                };
                info.width = static_cast<uint32_t>(
                        query_attr(V2_1::IComposerClient::Attribute::WIDTH));
                info.height = static_cast<uint32_t>(
                        query_attr(V2_1::IComposerClient::Attribute::HEIGHT));
                int32_t period = query_attr(V2_1::IComposerClient::Attribute::VSYNC_PERIOD);
                if (period > 0) {
                    info.refresh_mhz =
                            static_cast<uint32_t>(1000000000000ULL / static_cast<uint64_t>(period));
                }
                info.dpi_x = static_cast<uint32_t>(
                        query_attr(V2_1::IComposerClient::Attribute::DPI_X));
                info.dpi_y = static_cast<uint32_t>(
                        query_attr(V2_1::IComposerClient::Attribute::DPI_Y));
            }
        }

        std::lock_guard<std::mutex> lock(mu_);
        displays_[display_id] = info;
    }

    android::sp<V2_4::IComposer> composer24_;
    android::sp<V2_4::IComposerClient> client24_;
    android::sp<V2_1::IComposer> composer21_;
    android::sp<V2_1::IComposerClient> client21_;
    android::sp<Callback24> callback24_;
    android::sp<Callback21> callback21_;
    mutable std::mutex mu_;
    std::map<uint64_t, hwc_bridge_display_info_t> displays_;
};

}  // namespace

std::unique_ptr<IHwcBackend> CreateHidlComposerBackend() {
    return std::make_unique<HidlComposerBackend>();
}

}  // namespace harmonia::hwc
