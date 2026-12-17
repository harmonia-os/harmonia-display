#include "backend.h"

#include <aidl/android/hardware/graphics/composer3/BnComposerCallback.h>
#include <aidl/android/hardware/graphics/composer3/CommandResultPayload.h>
#include <aidl/android/hardware/graphics/composer3/DisplayAttribute.h>
#include <aidl/android/hardware/graphics/composer3/DisplayCommand.h>
#include <aidl/android/hardware/graphics/composer3/IComposer.h>
#include <aidl/android/hardware/graphics/composer3/IComposerClient.h>
#include <aidl/android/hardware/graphics/composer3/PowerMode.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <unistd.h>

namespace harmonia::hwc {

namespace aidl_hwc = aidl::android::hardware::graphics::composer3;
namespace aidl_common = aidl::android::hardware::graphics::common;
namespace aidl_drm = aidl::android::hardware::drm;

namespace {

constexpr const char* kComposer3Instance =
        "android.hardware.graphics.composer3.IComposer/default";

class AidlComposerBackend final : public IHwcBackend {
  public:
    hwc_bridge_backend_t Type() const override { return HWC_BRIDGE_BACKEND_AIDL_COMPOSER3; }

    bool Initialize() override {
        ndk::SpAIBinder binder(AServiceManager_checkService(kComposer3Instance));
        if (binder.get() == nullptr) {
            LOG(INFO) << "hwc-drm-bridge: AIDL composer3 service not registered ("
                      << kComposer3Instance << ")";
            return false;
        }

        composer_ = aidl_hwc::IComposer::fromBinder(binder);
        if (!composer_) {
            LOG(ERROR) << "hwc-drm-bridge: failed to bind AIDL IComposer interface";
            return false;
        }

        std::vector<aidl_hwc::Capability> caps;
        auto status = composer_->getCapabilities(&caps);
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 getCapabilities failed: "
                         << status.getDescription();
        }

        status = composer_->createClient(&client_);
        if (!status.isOk() || !client_) {
            LOG(ERROR) << "hwc-drm-bridge: composer3 createClient failed: "
                       << status.getDescription();
            composer_.reset();
            return false;
        }

        callback_ = ndk::SharedRefBase::make<CallbackImpl>(this);
        status = client_->registerCallback(callback_);
        if (!status.isOk()) {
            LOG(ERROR) << "hwc-drm-bridge: composer3 registerCallback failed: "
                       << status.getDescription();
            client_.reset();
            composer_.reset();
            return false;
        }

        LOG(INFO) << "hwc-drm-bridge: connected to AIDL composer3 (capabilities=" << caps.size()
                  << ")";
        return true;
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
        if (!client_) return false;
        auto mode = on ? aidl_hwc::PowerMode::ON : aidl_hwc::PowerMode::OFF;
        auto status = client_->setPowerMode(static_cast<int64_t>(display_id), mode);
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 setPowerMode failed: "
                         << status.getDescription();
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = displays_.find(display_id);
        if (it != displays_.end()) {
            it->second.power_on = on;
        }
        return true;
    }

    bool PresentDmabuf(uint64_t display_id, int dmabuf_fd, uint32_t width, uint32_t height,
                       uint32_t stride, int acquire_fence_fd, int* out_present_fence_fd) override {
        if (out_present_fence_fd) *out_present_fence_fd = -1;
        if (!client_ || dmabuf_fd < 0) return false;

        aidl_hwc::DisplayCommand cmd;
        cmd.display = static_cast<int64_t>(display_id);

        aidl_hwc::ClientTarget target;
        target.buffer.slot = 0;
        aidl::android::hardware::common::NativeHandle handle;
        int dup_fd = dup(dmabuf_fd);
        if (dup_fd < 0) return false;
        handle.fds.emplace_back(dup_fd);
        handle.ints = {static_cast<int32_t>(width), static_cast<int32_t>(height),
                       static_cast<int32_t>(stride)};
        target.buffer.handle = std::move(handle);
        if (acquire_fence_fd >= 0) {
            int dup_fence = dup(acquire_fence_fd);
            if (dup_fence >= 0) {
                target.buffer.fence = ndk::ScopedFileDescriptor(dup_fence);
            }
        }
        cmd.clientTarget = std::move(target);
        cmd.validateDisplay = true;
        cmd.acceptDisplayChanges = true;
        cmd.presentDisplay = true;

        std::vector<aidl_hwc::DisplayCommand> cmds;
        cmds.push_back(std::move(cmd));
        std::vector<aidl_hwc::CommandResultPayload> results;
        auto status = client_->executeCommands(cmds, &results);
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 executeCommands failed: "
                         << status.getDescription();
            return false;
        }

        for (const auto& res : results) {
            if (res.getTag() == aidl_hwc::CommandResultPayload::presentFence) {
                const auto& pf = res.get<aidl_hwc::CommandResultPayload::presentFence>();
                if (pf.display == static_cast<int64_t>(display_id) && pf.fence.get() >= 0 &&
                    out_present_fence_fd) {
                    *out_present_fence_fd = dup(pf.fence.get());
                }
            }
        }
        return true;
    }

  private:
    class CallbackImpl final : public aidl_hwc::BnComposerCallback {
      public:
        explicit CallbackImpl(AidlComposerBackend* owner) : owner_(owner) {}

        ndk::ScopedAStatus onHotplug(int64_t display, bool connected) override {
            owner_->HandleHotplug(static_cast<uint64_t>(display), connected);
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onHotplugEvent(int64_t display,
                                          aidl_common::DisplayHotplugEvent event) override {
            bool connected = (event == aidl_common::DisplayHotplugEvent::CONNECTED);
            owner_->HandleHotplug(static_cast<uint64_t>(display), connected);
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onRefresh(int64_t /*display*/) override {
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onSeamlessPossible(int64_t /*display*/) override {
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onVsync(int64_t /*display*/, int64_t /*timestamp*/,
                                   int32_t /*vsyncPeriodNanos*/) override {
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onVsyncPeriodTimingChanged(
                int64_t /*display*/,
                const aidl_hwc::VsyncPeriodChangeTimeline& /*updatedTimeline*/) override {
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onVsyncIdle(int64_t /*display*/) override {
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onRefreshRateChangedDebug(
                const aidl_hwc::RefreshRateChangedDebugData& /*data*/) override {
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onHdcpLevelsChanged(
                int64_t /*display*/, const aidl_drm::HdcpLevels& /*levels*/) override {
            return ndk::ScopedAStatus::ok();
        }

      private:
        AidlComposerBackend* owner_;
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
        std::snprintf(info.name, sizeof(info.name), "hwc3-display-%llu",
                      static_cast<unsigned long long>(display_id));

        int32_t active_cfg = 0;
        if (client_ && client_->getActiveConfig(static_cast<int64_t>(display_id), &active_cfg).isOk()) {
            int32_t val = 0;
            if (client_->getDisplayAttribute(static_cast<int64_t>(display_id), active_cfg,
                                             aidl_hwc::DisplayAttribute::WIDTH, &val)
                        .isOk()) {
                info.width = static_cast<uint32_t>(val);
            }
            if (client_->getDisplayAttribute(static_cast<int64_t>(display_id), active_cfg,
                                             aidl_hwc::DisplayAttribute::HEIGHT, &val)
                        .isOk()) {
                info.height = static_cast<uint32_t>(val);
            }
            if (client_->getDisplayAttribute(static_cast<int64_t>(display_id), active_cfg,
                                             aidl_hwc::DisplayAttribute::VSYNC_PERIOD, &val)
                        .isOk() &&
                val > 0) {
                info.refresh_mhz = static_cast<uint32_t>(1000000000000ULL / static_cast<uint64_t>(val));
            }
            if (client_->getDisplayAttribute(static_cast<int64_t>(display_id), active_cfg,
                                             aidl_hwc::DisplayAttribute::DPI_X, &val)
                        .isOk()) {
                info.dpi_x = static_cast<uint32_t>(val);
            }
            if (client_->getDisplayAttribute(static_cast<int64_t>(display_id), active_cfg,
                                             aidl_hwc::DisplayAttribute::DPI_Y, &val)
                        .isOk()) {
                info.dpi_y = static_cast<uint32_t>(val);
            }
        }

        std::lock_guard<std::mutex> lock(mu_);
        displays_[display_id] = info;
    }

    std::shared_ptr<aidl_hwc::IComposer> composer_;
    std::shared_ptr<aidl_hwc::IComposerClient> client_;
    std::shared_ptr<CallbackImpl> callback_;
    mutable std::mutex mu_;
    std::map<uint64_t, hwc_bridge_display_info_t> displays_;
};

}  // namespace

std::unique_ptr<IHwcBackend> CreateAidlComposerBackend() {
    return std::make_unique<AidlComposerBackend>();
}

}  // namespace harmonia::hwc
