#include "bridge_service.h"

#include <android-base/logging.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <vector>

extern "C" const char* hwc_bridge_backend_name(hwc_bridge_backend_t backend) {
    switch (backend) {
        case HWC_BRIDGE_BACKEND_AIDL_COMPOSER3: return "aidl-composer3";
        case HWC_BRIDGE_BACKEND_HIDL_COMPOSER2: return "hidl-composer2";
        case HWC_BRIDGE_BACKEND_DRM_DIRECT:     return "drm-direct";
        default:                                return "none";
    }
}

extern "C" const char* hwc_bridge_power_mode_name(hwc_bridge_power_mode_t mode) {
    switch (mode) {
        case HWC_BRIDGE_POWER_ON:           return "ON";
        case HWC_BRIDGE_POWER_DOZE:         return "DOZE";
        case HWC_BRIDGE_POWER_DOZE_SUSPEND: return "DOZE_SUSPEND";
        default:                            return "OFF";
    }
}

extern "C" const char* hwc_bridge_default_socket_path(void) {
    const char* env = std::getenv(HWC_DRM_BRIDGE_SOCKET_ENV);
    if (env != nullptr && env[0] != '\0') return env;
    struct stat st{};
    if (stat(HWC_DRM_BRIDGE_SOCKET_PATH, &st) == 0) return HWC_DRM_BRIDGE_SOCKET_PATH;
    if (stat(HWC_DRM_BRIDGE_FALLBACK_SOCKET_PATH, &st) == 0) {
        return HWC_DRM_BRIDGE_FALLBACK_SOCKET_PATH;
    }
    return HWC_DRM_BRIDGE_SOCKET_PATH;
}

extern "C" int hwc_bridge_ctl_request_at(const char* socket_path, const char* command,
                                         char* out_buf, uint32_t out_cap) {
    if (!command || !out_buf || out_cap == 0) return -1;
    const char* path = (socket_path && socket_path[0] != '\0') ? socket_path
                                                               : hwc_bridge_default_socket_path();

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    std::string req(command);
    if (req.empty() || req.back() != '\n') req.push_back('\n');
    ssize_t w = write(fd, req.data(), req.size());
    if (w < 0) {
        close(fd);
        return -1;
    }
    shutdown(fd, SHUT_WR);

    uint32_t total = 0;
    while (total + 1 < out_cap) {
        ssize_t n = read(fd, out_buf + total, out_cap - 1 - total);
        if (n <= 0) break;
        total += static_cast<uint32_t>(n);
    }
    out_buf[total] = '\0';
    close(fd);
    return static_cast<int>(total);
}

extern "C" int hwc_bridge_ctl_request(const char* command, char* out_buf, uint32_t out_cap) {
    return hwc_bridge_ctl_request_at(nullptr, command, out_buf, out_cap);
}

namespace harmonia::hwc {

namespace {

void EnsureParentDir(const std::string& path) {
    auto slash = path.find_last_of('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = path.substr(0, slash);
    (void)mkdir(dir.c_str(), 0755);
}

int TryBindUnixSocket(const std::string& path) {
    EnsureParentDir(path);
    unlink(path.c_str());

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());

    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    chmod(path.c_str(), 0666);
    if (listen(fd, 8) != 0) {
        close(fd);
        unlink(path.c_str());
        return -1;
    }
    return fd;
}

bool ParsePowerMode(const std::string& s, hwc_bridge_power_mode_t* out) {
    if (s == "on" || s == "ON" || s == "1") {
        *out = HWC_BRIDGE_POWER_ON;
        return true;
    }
    if (s == "off" || s == "OFF" || s == "0") {
        *out = HWC_BRIDGE_POWER_OFF;
        return true;
    }
    if (s == "doze" || s == "DOZE") {
        *out = HWC_BRIDGE_POWER_DOZE;
        return true;
    }
    if (s == "doze_suspend" || s == "DOZE_SUSPEND") {
        *out = HWC_BRIDGE_POWER_DOZE_SUSPEND;
        return true;
    }
    return false;
}

}  // namespace

BridgeService::~BridgeService() {
    Stop();
}

bool BridgeService::BindControlSocket(const std::string& requested) {
    std::vector<std::string> candidates;
    if (!requested.empty()) {
        candidates.push_back(requested);
    } else if (const char* env = std::getenv(HWC_DRM_BRIDGE_SOCKET_ENV);
               env != nullptr && env[0] != '\0') {
        candidates.emplace_back(env);
    } else {
        candidates.emplace_back(HWC_DRM_BRIDGE_SOCKET_PATH);
        candidates.emplace_back(HWC_DRM_BRIDGE_FALLBACK_SOCKET_PATH);
    }

    for (const auto& path : candidates) {
        int fd = TryBindUnixSocket(path);
        if (fd >= 0) {
            listen_fd_ = fd;
            socket_path_ = path;
            return true;
        }
        PLOG(WARNING) << "hwc-drm-bridge: bind(" << path << ") failed";
    }
    return false;
}

bool BridgeService::Initialize(const BridgeOptions& opts) {
    uint32_t wait_ms = opts.wait_hwc_ms;
    if (wait_ms == 0) {
        if (const char* env = std::getenv("HWC_WAIT_MS"); env != nullptr && env[0] != '\0') {
            wait_ms = static_cast<uint32_t>(std::strtoul(env, nullptr, 10));
        }
    }

    // 1. Open best DRM card (preferring vkms/writeback when present) and release DRM master.
    drm_.OpenBestCard();

    // 2. Probe Android HWComposer HALs: AIDL composer3 first, then HIDL composer@2.4/2.1.
    auto aidl_backend = CreateAidlComposerBackend();
    if (aidl_backend && aidl_backend->Initialize(wait_ms)) {
        backend_ = std::move(aidl_backend);
    } else {
        auto hidl_backend = CreateHidlComposerBackend();
        if (hidl_backend && hidl_backend->Initialize(wait_ms)) {
            backend_ = std::move(hidl_backend);
        }
    }

    // 3. Bind Unix control socket.
    if (!BindControlSocket(opts.socket_path)) {
        LOG(ERROR) << "hwc-drm-bridge: unable to bind any control socket";
        return false;
    }

    running_.store(true);

    if (opts.auto_pump && backend_ && drm_.IsOpen()) {
        StartPump();
    }

    auto st = GetStatus();
    LOG(INFO) << "hwc-drm-bridge: ready (backend=" << hwc_bridge_backend_name(st.backend)
              << ", drm=" << (st.drm_ready ? st.drm_node : "none")
              << ", driver=" << (st.drm_ready ? st.drm_driver : "none")
              << ", displays=" << st.display_count << ", socket=" << st.socket_path
              << ", pump=" << (st.pump_running ? 1 : 0) << ")";
    return true;
}

hwc_bridge_status_t BridgeService::GetStatus() const {
    hwc_bridge_status_t st{};
    if (backend_) {
        st.backend = backend_->Type();
    } else if (drm_.IsOpen()) {
        st.backend = HWC_BRIDGE_BACKEND_DRM_DIRECT;
    } else {
        st.backend = HWC_BRIDGE_BACKEND_NONE;
    }

    st.drm_ready = drm_.IsOpen();
    st.drm_atomic = drm_.HasAtomic();
    st.drm_writeback = drm_.HasWriteback();
    st.gralloc_ready = gralloc_.IsAllocated();
    st.pump_running = pump_running_.load();
    st.drm_writeback_connector_id = drm_.WritebackConnectorId();
    st.frames_presented = frames_presented_.load();
    std::snprintf(st.drm_node, sizeof(st.drm_node), "%s",
                  drm_.IsOpen() ? drm_.NodePath().c_str() : "none");
    std::snprintf(st.drm_driver, sizeof(st.drm_driver), "%s",
                  drm_.IsOpen() ? drm_.DriverName().c_str() : "none");
    std::snprintf(st.socket_path, sizeof(st.socket_path), "%s", socket_path_.c_str());

    auto displays = GetDisplays();
    st.display_count = static_cast<uint32_t>(displays.size());
    return st;
}

std::vector<hwc_bridge_display_info_t> BridgeService::GetDisplays() const {
    if (backend_) {
        auto hwc_displays = backend_->GetDisplays();
        if (!hwc_displays.empty()) return hwc_displays;
    }
    return drm_.Displays();
}

bool BridgeService::ResolvePrimaryDisplay(uint64_t* out_id) const {
    auto displays = GetDisplays();
    for (const auto& d : displays) {
        if (d.connected && d.width > 0 && d.height > 0) {
            *out_id = d.id;
            return true;
        }
    }
    if (!displays.empty()) {
        *out_id = displays[0].id;
        return true;
    }
    return false;
}

bool BridgeService::EnsureDisplayReady(uint64_t display_id, uint32_t* out_w, uint32_t* out_h) {
    if (!backend_) return false;
    auto displays = backend_->GetDisplays();
    uint32_t w = 0;
    uint32_t h = 0;
    bool power_on = false;
    bool found = false;
    for (const auto& d : displays) {
        if (d.id == display_id) {
            w = d.width;
            h = d.height;
            power_on = d.power_on;
            found = true;
            break;
        }
    }
    if (!found || w == 0 || h == 0) return false;

    if (!power_on) {
        (void)backend_->SetPowerMode(display_id, HWC_BRIDGE_POWER_ON);
    }
    if (slot_count_display_id_ != display_id) {
        (void)backend_->SetClientTargetSlotCount(display_id, GrallocPool::kSlotCount);
        slot_count_display_id_ = display_id;
    }
    if (!gralloc_.EnsureAllocated(w, h)) return false;

    *out_w = w;
    *out_h = h;
    return true;
}

bool BridgeService::StartPump() {
    std::lock_guard<std::mutex> lock(pump_mu_);
    if (pump_running_.load()) return true;
    if (!backend_ || !drm_.IsOpen()) return false;
    pump_running_.store(true);
    pump_thread_ = std::thread(&BridgeService::PumpLoop, this);
    return true;
}

void BridgeService::StopPump() {
    std::lock_guard<std::mutex> lock(pump_mu_);
    if (!pump_running_.exchange(false)) return;
    if (pump_thread_.joinable()) {
        pump_thread_.join();
    }
}

void BridgeService::PumpLoop() {
    LOG(INFO) << "hwc-drm-bridge: frame-pump started";
    std::vector<uint8_t> scratch;
    uint32_t last_fb_id = 0;
    uint64_t active_display = UINT64_MAX;
    bool vsync_on = false;

    while (running_.load() && pump_running_.load()) {
        uint64_t did = 0;
        if (!ResolvePrimaryDisplay(&did)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        if (did != active_display) {
            if (vsync_on && active_display != UINT64_MAX) {
                (void)backend_->SetVsyncEnabled(active_display, false);
            }
            active_display = did;
            vsync_on = backend_->SetVsyncEnabled(did, true);
            last_fb_id = 0;
        }

        (void)backend_->WaitForVsync(did, 33);
        if (!running_.load() || !pump_running_.load()) break;

        uint32_t w = 0, h = 0, stride = 0, fb_id = 0;
        bool swap_rb = true;
        if (!drm_.CaptureActiveScanout(&scratch, &w, &h, &stride, &swap_rb, &fb_id)) {
            continue;
        }
        (void)last_fb_id;

        std::lock_guard<std::mutex> plock(present_mu_);
        uint32_t dw = 0, dh = 0;
        if (!EnsureDisplayReady(did, &dw, &dh)) continue;

        uint32_t slot = 0;
        if (!gralloc_.AcquireNextSlot(&slot)) continue;

        int acq_fence = -1;
        if (!gralloc_.CopyPixels(slot, scratch.data(), stride, w, h, swap_rb, &acq_fence)) {
            continue;
        }

        int present_fence = -1;
        bool ok = backend_->PresentBuffer(did, slot, gralloc_.Handle(slot), dw, dh, acq_fence,
                                          &present_fence);
        if (acq_fence >= 0) close(acq_fence);
        gralloc_.SetReleaseFence(slot, present_fence);
        if (ok) {
            frames_presented_.fetch_add(1);
            last_fb_id = fb_id;
        }
    }

    if (vsync_on && active_display != UINT64_MAX && backend_) {
        (void)backend_->SetVsyncEnabled(active_display, false);
    }
    LOG(INFO) << "hwc-drm-bridge: frame-pump stopped";
}

std::string BridgeService::HandleCommand(const std::string& raw_cmd) {
    std::string trimmed = raw_cmd;
    while (!trimmed.empty() &&
           (trimmed.back() == '\n' || trimmed.back() == '\r' || trimmed.back() == ' ')) {
        trimmed.pop_back();
    }

    std::istringstream iss(trimmed);
    std::string cmd;
    iss >> cmd;

    if (cmd == "PING") {
        return "PONG\n";
    }

    if (cmd == "STATUS") {
        auto st = GetStatus();
        std::ostringstream oss;
        oss << "backend=" << hwc_bridge_backend_name(st.backend) << "\n"
            << "socket_path=" << st.socket_path << "\n"
            << "drm_ready=" << (st.drm_ready ? 1 : 0) << "\n"
            << "drm_node=" << st.drm_node << "\n"
            << "drm_driver=" << st.drm_driver << "\n"
            << "drm_atomic=" << (st.drm_atomic ? 1 : 0) << "\n"
            << "drm_writeback=" << (st.drm_writeback ? 1 : 0) << "\n"
            << "drm_writeback_connector=" << st.drm_writeback_connector_id << "\n"
            << "gralloc_ready=" << (st.gralloc_ready ? 1 : 0) << "\n"
            << "pump_running=" << (st.pump_running ? 1 : 0) << "\n"
            << "display_count=" << st.display_count << "\n"
            << "frames_presented=" << st.frames_presented << "\n";
        return oss.str();
    }

    if (cmd == "DISPLAYS") {
        auto displays = GetDisplays();
        std::ostringstream oss;
        for (const auto& d : displays) {
            oss << "id=" << d.id << " name=" << d.name << " mode=" << d.width << "x" << d.height
                << "@" << (d.refresh_mhz / 1000) << "Hz"
                << " cfg=" << d.active_config << " modes=" << d.mode_count
                << " dpi=" << d.dpi_x << "x" << d.dpi_y
                << " connected=" << (d.connected ? 1 : 0)
                << " power=" << hwc_bridge_power_mode_name(d.power_mode)
                << " vsync=" << (d.vsync_enabled ? 1 : 0) << " vsync_count=" << d.vsync_count
                << " brightness=" << d.brightness << "\n";
        }
        if (displays.empty()) {
            oss << "(no displays)\n";
        }
        return oss.str();
    }

    if (cmd == "MODES") {
        uint64_t did = 0;
        if (!(iss >> did) && !ResolvePrimaryDisplay(&did)) {
            return "ERR no display\n";
        }
        if (!backend_) return "ERR no HWC backend\n";
        auto modes = backend_->GetDisplayModes(did);
        std::ostringstream oss;
        for (const auto& m : modes) {
            oss << "config=" << m.config_id << " mode=" << m.width << "x" << m.height << "@"
                << (m.refresh_mhz / 1000) << "Hz dpi=" << m.dpi_x << "x" << m.dpi_y << "\n";
        }
        if (modes.empty()) oss << "(no modes)\n";
        return oss.str();
    }

    if (cmd == "POWER") {
        uint64_t did = 0;
        std::string mode_str;
        if (!(iss >> did >> mode_str)) return "ERR usage: POWER <id> <on|off|doze|doze_suspend>\n";
        hwc_bridge_power_mode_t mode{};
        if (!ParsePowerMode(mode_str, &mode)) return "ERR invalid power mode\n";
        if (!backend_) return "ERR no HWC backend\n";
        return backend_->SetPowerMode(did, mode) ? "OK\n" : "ERR setPowerMode failed\n";
    }

    if (cmd == "BRIGHTNESS") {
        uint64_t did = 0;
        float val = 0.0f;
        if (!(iss >> did >> val)) return "ERR usage: BRIGHTNESS <id> <0.0-1.0>\n";
        if (!backend_) return "ERR no HWC backend\n";
        return backend_->SetBrightness(did, val) ? "OK\n" : "ERR setBrightness failed\n";
    }

    if (cmd == "MODE") {
        uint64_t did = 0;
        int32_t cfg = 0;
        if (!(iss >> did >> cfg)) return "ERR usage: MODE <id> <config_id>\n";
        if (!backend_) return "ERR no HWC backend\n";
        return backend_->SetActiveConfig(did, cfg) ? "OK\n" : "ERR setActiveConfig failed\n";
    }

    if (cmd == "VSYNC") {
        uint64_t did = 0;
        std::string en;
        if (!(iss >> did >> en)) return "ERR usage: VSYNC <id> <on|off>\n";
        if (!backend_) return "ERR no HWC backend\n";
        bool enable = (en == "on" || en == "ON" || en == "1");
        return backend_->SetVsyncEnabled(did, enable) ? "OK\n" : "ERR setVsyncEnabled failed\n";
    }

    if (cmd == "TEST_FRAME") {
        if (!backend_) return "ERR no HWC backend\n";
        uint64_t did = 0;
        if (!(iss >> did) && !ResolvePrimaryDisplay(&did)) {
            return "ERR no display\n";
        }
        std::lock_guard<std::mutex> plock(present_mu_);
        uint32_t w = 0, h = 0;
        if (!EnsureDisplayReady(did, &w, &h)) {
            return "ERR failed to prepare display or gralloc\n";
        }
        uint32_t slot = 0;
        if (!gralloc_.AcquireNextSlot(&slot)) {
            return "ERR failed to acquire gralloc slot\n";
        }
        uint64_t idx = frames_presented_.load();
        int acq_fence = -1;
        if (!gralloc_.FillTestPattern(slot, idx, &acq_fence)) {
            return "ERR failed to render test pattern\n";
        }
        int present_fence = -1;
        bool ok = backend_->PresentBuffer(did, slot, gralloc_.Handle(slot), w, h, acq_fence,
                                          &present_fence);
        if (acq_fence >= 0) close(acq_fence);
        gralloc_.SetReleaseFence(slot, present_fence);
        if (!ok) return "ERR present failed\n";

        uint64_t count = frames_presented_.fetch_add(1) + 1;
        std::ostringstream oss;
        oss << "OK frame=" << count << " display=" << did << " mode=" << w << "x" << h
            << " slot=" << slot << "\n";
        return oss.str();
    }

    if (cmd == "PUMP") {
        std::string action;
        if (!(iss >> action)) return "ERR usage: PUMP <start|stop>\n";
        if (action == "start") {
            return StartPump() ? "OK\n" : "ERR cannot start pump (need HWC + DRM)\n";
        }
        if (action == "stop") {
            StopPump();
            return "OK\n";
        }
        return "ERR usage: PUMP <start|stop>\n";
    }

    return "ERR unknown command\n";
}

int BridgeService::RunControlLoop() {
    if (listen_fd_ < 0) return 1;
    running_.store(true);

    while (running_.load()) {
        struct pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        int r = poll(&pfd, 1, 250);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) continue;

        int client = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) continue;

        char buf[512]{};
        ssize_t n = read(client, buf, sizeof(buf) - 1);
        if (n > 0) {
            std::string reply = HandleCommand(std::string(buf, static_cast<size_t>(n)));
            (void)write(client, reply.data(), reply.size());
        }
        close(client);
    }

    Stop();
    return 0;
}

void BridgeService::RequestStop() {
    running_.store(false);
}

void BridgeService::Stop() {
    running_.store(false);
    StopPump();
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
        if (!socket_path_.empty()) {
            unlink(socket_path_.c_str());
        }
    }
    gralloc_.ReleaseAll();
}

}  // namespace harmonia::hwc
