#include "backend.h"

#include <aidl/android/hardware/graphics/common/BlendMode.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/FRect.h>
#include <aidl/android/hardware/graphics/common/Rect.h>
#include <aidl/android/hardware/graphics/composer3/BnComposerCallback.h>
#include <aidl/android/hardware/graphics/composer3/ColorMode.h>
#include <aidl/android/hardware/graphics/composer3/CommandResultPayload.h>
#include <aidl/android/hardware/graphics/composer3/Composition.h>
#include <aidl/android/hardware/graphics/composer3/DisplayAttribute.h>
#include <aidl/android/hardware/graphics/composer3/DisplayBrightness.h>
#include <aidl/android/hardware/graphics/composer3/DisplayCommand.h>
#include <aidl/android/hardware/graphics/composer3/IComposer.h>
#include <aidl/android/hardware/graphics/composer3/IComposerClient.h>
#include <aidl/android/hardware/graphics/composer3/LayerCommand.h>
#include <aidl/android/hardware/graphics/composer3/ParcelableBlendMode.h>
#include <aidl/android/hardware/graphics/composer3/ParcelableComposition.h>
#include <aidl/android/hardware/graphics/composer3/PlaneAlpha.h>
#include <aidl/android/hardware/graphics/composer3/PowerMode.h>
#include <aidl/android/hardware/graphics/composer3/RenderIntent.h>
#include <aidl/android/hardware/graphics/composer3/ZOrder.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

namespace harmonia::hwc {

namespace aidl_hwc = aidl::android::hardware::graphics::composer3;
namespace aidl_common = aidl::android::hardware::graphics::common;
namespace aidl_drm = aidl::android::hardware::drm;

namespace {

constexpr const char* kComposer3Instance =
        "android.hardware.graphics.composer3.IComposer/default";

aidl_hwc::PowerMode ToAidlPowerMode(hwc_bridge_power_mode_t mode) {
    switch (mode) {
        case HWC_BRIDGE_POWER_ON:           return aidl_hwc::PowerMode::ON;
        case HWC_BRIDGE_POWER_DOZE:         return aidl_hwc::PowerMode::DOZE;
        case HWC_BRIDGE_POWER_DOZE_SUSPEND: return aidl_hwc::PowerMode::DOZE_SUSPEND;
        default:                            return aidl_hwc::PowerMode::OFF;
    }
}

class AidlComposerBackend final : public IHwcBackend {
  public:
    hwc_bridge_backend_t Type() const override { return HWC_BRIDGE_BACKEND_AIDL_COMPOSER3; }

    bool Initialize(uint32_t wait_ms) override {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
        ndk::SpAIBinder binder;
        for (;;) {
            binder = ndk::SpAIBinder(AServiceManager_checkService(kComposer3Instance));
            if (binder.get() != nullptr) break;
            if (std::chrono::steady_clock::now() >= deadline) {
                LOG(INFO) << "hwc-drm-bridge: AIDL composer3 service not registered ("
                          << kComposer3Instance << ")";
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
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

    std::vector<hwc_bridge_mode_info_t> GetDisplayModes(uint64_t display_id) const override {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = modes_.find(display_id);
        if (it == modes_.end()) return {};
        return it->second;
    }

    bool SetPowerMode(uint64_t display_id, hwc_bridge_power_mode_t mode) override {
        if (!client_) return false;
        auto status = client_->setPowerMode(static_cast<int64_t>(display_id), ToAidlPowerMode(mode));
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 setPowerMode(" << display_id
                         << ") failed: " << status.getDescription();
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
        if (!client_) return false;
        auto status = client_->setActiveConfig(static_cast<int64_t>(display_id), config_id);
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 setActiveConfig(" << display_id << ", "
                         << config_id << ") failed: " << status.getDescription();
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
        if (!client_) return false;
        float clamped = std::clamp(brightness, 0.0f, 1.0f);
        aidl_hwc::DisplayCommand cmd;
        cmd.display = static_cast<int64_t>(display_id);
        aidl_hwc::DisplayBrightness b;
        b.brightness = clamped;
        cmd.brightness = b;

        std::vector<aidl_hwc::DisplayCommand> cmds;
        cmds.push_back(std::move(cmd));
        std::vector<aidl_hwc::CommandResultPayload> results;
        auto status = client_->executeCommands(cmds, &results);
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 setBrightness failed: "
                         << status.getDescription();
            return false;
        }
        for (const auto& res : results) {
            if (res.getTag() == aidl_hwc::CommandResultPayload::error) {
                const auto& err = res.get<aidl_hwc::CommandResultPayload::error>();
                LOG(WARNING) << "hwc-drm-bridge: composer3 brightness command error="
                             << err.errorCode;
                return false;
            }
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = displays_.find(display_id);
        if (it != displays_.end()) {
            it->second.brightness = clamped;
        }
        return true;
    }

    bool SetVsyncEnabled(uint64_t display_id, bool enabled) override {
        if (!client_) return false;
        auto status = client_->setVsyncEnabled(static_cast<int64_t>(display_id), enabled);
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 setVsyncEnabled failed: "
                         << status.getDescription();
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
        if (!client_) return false;
        auto status = client_->setClientTargetSlotCount(static_cast<int64_t>(display_id),
                                                        static_cast<int32_t>(count));
        if (!status.isOk()) {
            LOG(WARNING) << "hwc-drm-bridge: composer3 setClientTargetSlotCount failed: "
                         << status.getDescription();
            return false;
        }
        return true;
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
        if (!client_ || handle == nullptr) return false;

        const int64_t did = static_cast<int64_t>(display_id);
        int64_t layer_id = EnsureClientLayer(display_id, width, height);

        aidl_hwc::DisplayCommand cmd;
        cmd.display = did;

        if (layer_id >= 0) {
            aidl_hwc::LayerCommand lcmd;
            lcmd.layer = layer_id;
            lcmd.composition = aidl_hwc::ParcelableComposition{aidl_hwc::Composition::CLIENT};
            lcmd.blendMode = aidl_hwc::ParcelableBlendMode{aidl_common::BlendMode::NONE};
            lcmd.planeAlpha = aidl_hwc::PlaneAlpha{1.0f};
            lcmd.z = aidl_hwc::ZOrder{0};
            aidl_common::Rect frame{0, 0, static_cast<int32_t>(width),
                                    static_cast<int32_t>(height)};
            lcmd.displayFrame = frame;
            lcmd.sourceCrop = aidl_common::FRect{0.0f, 0.0f, static_cast<float>(width),
                                                 static_cast<float>(height)};
            lcmd.visibleRegion.emplace();
            lcmd.visibleRegion->push_back(frame);
            cmd.layers.push_back(std::move(lcmd));
        }

        aidl_hwc::ClientTarget target;
        target.buffer.slot = static_cast<int32_t>(slot);
        target.buffer.handle = android::dupToAidl(handle);
        if (acquire_fence_fd >= 0) {
            int dup_fence = dup(acquire_fence_fd);
            if (dup_fence >= 0) {
                target.buffer.fence = ndk::ScopedFileDescriptor(dup_fence);
            }
        }
        target.dataspace = aidl_common::Dataspace::UNKNOWN;
        aidl_common::Rect damage{0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
        target.damage.push_back(damage);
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

        bool ok = true;
        for (const auto& res : results) {
            if (res.getTag() == aidl_hwc::CommandResultPayload::error) {
                const auto& err = res.get<aidl_hwc::CommandResultPayload::error>();
                LOG(WARNING) << "hwc-drm-bridge: composer3 present error cmdIndex="
                             << err.commandIndex << " code=" << err.errorCode;
                ok = false;
            } else if (res.getTag() == aidl_hwc::CommandResultPayload::presentFence) {
                const auto& pf = res.get<aidl_hwc::CommandResultPayload::presentFence>();
                if (pf.display == static_cast<int64_t>(display_id) && pf.fence.get() >= 0 &&
                    out_present_fence_fd) {
                    *out_present_fence_fd = dup(pf.fence.get());
                }
            }
        }
        return ok;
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

        ndk::ScopedAStatus onRefresh(int64_t display) override {
            owner_->NotifyVsync(static_cast<uint64_t>(display), false);
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onSeamlessPossible(int64_t /*display*/) override {
            return ndk::ScopedAStatus::ok();
        }

        ndk::ScopedAStatus onVsync(int64_t display, int64_t /*timestamp*/,
                                   int32_t /*vsyncPeriodNanos*/) override {
            owner_->NotifyVsync(static_cast<uint64_t>(display), true);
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

    hwc_bridge_mode_info_t QueryMode(int64_t display_id, int32_t cfg) {
        hwc_bridge_mode_info_t m{};
        m.config_id = cfg;
        int32_t val = 0;
        if (client_->getDisplayAttribute(display_id, cfg, aidl_hwc::DisplayAttribute::WIDTH, &val)
                    .isOk()) {
            m.width = static_cast<uint32_t>(val);
        }
        if (client_->getDisplayAttribute(display_id, cfg, aidl_hwc::DisplayAttribute::HEIGHT, &val)
                    .isOk()) {
            m.height = static_cast<uint32_t>(val);
        }
        if (client_->getDisplayAttribute(display_id, cfg, aidl_hwc::DisplayAttribute::VSYNC_PERIOD,
                                         &val)
                    .isOk() &&
            val > 0) {
            m.refresh_mhz =
                    static_cast<uint32_t>(1000000000000ULL / static_cast<uint64_t>(val));
        }
        if (client_->getDisplayAttribute(display_id, cfg, aidl_hwc::DisplayAttribute::DPI_X, &val)
                    .isOk()) {
            m.dpi_x = static_cast<uint32_t>(val);
        }
        if (client_->getDisplayAttribute(display_id, cfg, aidl_hwc::DisplayAttribute::DPI_Y, &val)
                    .isOk()) {
            m.dpi_y = static_cast<uint32_t>(val);
        }
        return m;
    }

    int64_t EnsureClientLayer(uint64_t display_id, uint32_t /*w*/, uint32_t /*h*/) {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = client_layers_.find(display_id);
        if (it != client_layers_.end()) return it->second;
        int64_t layer_id = -1;
        if (client_ &&
            client_->createLayer(static_cast<int64_t>(display_id), 1, &layer_id).isOk() &&
            layer_id >= 0) {
            client_layers_[display_id] = layer_id;
            return layer_id;
        }
        return -1;
    }

    void HandleHotplug(uint64_t display_id, bool connected) {
        if (!connected) {
            std::lock_guard<std::mutex> lock(mu_);
            displays_.erase(display_id);
            modes_.erase(display_id);
            vsync_seq_.erase(display_id);
            client_layers_.erase(display_id);
            return;
        }

        hwc_bridge_display_info_t info{};
        info.id = display_id;
        info.connected = true;
        info.brightness = -1.0f;
        std::snprintf(info.name, sizeof(info.name), "hwc3-display-%llu",
                      static_cast<unsigned long long>(display_id));

        std::vector<hwc_bridge_mode_info_t> mode_list;
        const int64_t did = static_cast<int64_t>(display_id);
        if (client_) {
            std::string dname;
            if (client_->getDisplayName(did, &dname).isOk() && !dname.empty()) {
                std::snprintf(info.name, sizeof(info.name), "%s", dname.c_str());
            }

            std::vector<int32_t> cfgs;
            if (client_->getDisplayConfigs(did, &cfgs).isOk()) {
                for (int32_t c : cfgs) {
                    mode_list.push_back(QueryMode(did, c));
                }
            }

            int32_t active_cfg = 0;
            if (client_->getActiveConfig(did, &active_cfg).isOk()) {
                info.active_config = active_cfg;
                auto active = QueryMode(did, active_cfg);
                info.width = active.width;
                info.height = active.height;
                info.refresh_mhz = active.refresh_mhz;
                info.dpi_x = active.dpi_x;
                info.dpi_y = active.dpi_y;
            } else if (!mode_list.empty()) {
                info.active_config = mode_list[0].config_id;
                info.width = mode_list[0].width;
                info.height = mode_list[0].height;
                info.refresh_mhz = mode_list[0].refresh_mhz;
                info.dpi_x = mode_list[0].dpi_x;
                info.dpi_y = mode_list[0].dpi_y;
            }
            info.mode_count = static_cast<uint32_t>(mode_list.size());

            // Configure default color mode (best effort).
            (void)client_->setColorMode(did, aidl_hwc::ColorMode::NATIVE,
                                        aidl_hwc::RenderIntent::COLORIMETRIC);
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            displays_[display_id] = info;
            modes_[display_id] = std::move(mode_list);
        }
        LOG(INFO) << "hwc-drm-bridge: HWC3 display hotplug id=" << display_id
                  << " name=\"" << info.name << "\" mode=" << info.width << "x" << info.height
                  << "@" << (info.refresh_mhz / 1000) << "Hz (configs=" << info.mode_count << ")";
    }

    std::shared_ptr<aidl_hwc::IComposer> composer_;
    std::shared_ptr<aidl_hwc::IComposerClient> client_;
    std::shared_ptr<CallbackImpl> callback_;
    mutable std::mutex mu_;
    std::condition_variable vsync_cv_;
    std::map<uint64_t, hwc_bridge_display_info_t> displays_;
    std::map<uint64_t, std::vector<hwc_bridge_mode_info_t>> modes_;
    std::map<uint64_t, uint64_t> vsync_seq_;
    std::map<uint64_t, int64_t> client_layers_;
};

}  // namespace

std::unique_ptr<IHwcBackend> CreateAidlComposerBackend() {
    return std::make_unique<AidlComposerBackend>();
}

}  // namespace harmonia::hwc
