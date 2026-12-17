#include "bridge_service.h"

#include <android-base/logging.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <sstream>

extern "C" const char* hwc_bridge_backend_name(hwc_bridge_backend_t backend) {
    switch (backend) {
        case HWC_BRIDGE_BACKEND_AIDL_COMPOSER3: return "aidl-composer3";
        case HWC_BRIDGE_BACKEND_HIDL_COMPOSER2: return "hidl-composer2";
        case HWC_BRIDGE_BACKEND_DRM_DIRECT:     return "drm-direct";
        default:                                return "none";
    }
}

extern "C" int hwc_bridge_ctl_request(const char* command, char* out_buf, uint32_t out_cap) {
    if (!command || !out_buf || out_cap == 0) return -1;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", HWC_DRM_BRIDGE_SOCKET_PATH);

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

namespace harmonia::hwc {

BridgeService::~BridgeService() {
    Stop();
}

bool BridgeService::Initialize() {
    // 1. Open kernel virtual/physical DRM device (/dev/dri/card0) if available.
    drm_.OpenBestCard();

    // 2. Probe Android HWComposer HALs: AIDL composer3 first, then HIDL composer@2.4/2.1.
    auto aidl_backend = CreateAidlComposerBackend();
    if (aidl_backend && aidl_backend->Initialize()) {
        backend_ = std::move(aidl_backend);
    } else {
        auto hidl_backend = CreateHidlComposerBackend();
        if (hidl_backend && hidl_backend->Initialize()) {
            backend_ = std::move(hidl_backend);
        }
    }

    // 3. Create Unix control socket at /run/hwc-drm-bridge.sock.
    mkdir("/run", 0755);
    unlink(HWC_DRM_BRIDGE_SOCKET_PATH);

    listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        PLOG(ERROR) << "hwc-drm-bridge: socket() failed";
        return false;
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", HWC_DRM_BRIDGE_SOCKET_PATH);

    if (bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        PLOG(ERROR) << "hwc-drm-bridge: bind(" << HWC_DRM_BRIDGE_SOCKET_PATH << ") failed";
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    chmod(HWC_DRM_BRIDGE_SOCKET_PATH, 0666);

    if (listen(listen_fd_, 8) != 0) {
        PLOG(ERROR) << "hwc-drm-bridge: listen() failed";
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    auto st = GetStatus();
    LOG(INFO) << "hwc-drm-bridge: ready (backend=" << hwc_bridge_backend_name(st.backend)
              << ", drm=" << (st.drm_ready ? st.drm_node : "none")
              << ", driver=" << (st.drm_ready ? st.drm_driver : "none")
              << ", displays=" << st.display_count << ")";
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
    st.drm_writeback_connector_id = drm_.WritebackConnectorId();
    st.frames_presented = frames_presented_.load();
    std::snprintf(st.drm_node, sizeof(st.drm_node), "%s",
                  drm_.IsOpen() ? drm_.NodePath().c_str() : "none");
    std::snprintf(st.drm_driver, sizeof(st.drm_driver), "%s",
                  drm_.IsOpen() ? drm_.DriverName().c_str() : "none");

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

std::string BridgeService::HandleCommand(const std::string& raw_cmd) {
    std::string cmd = raw_cmd;
    while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' ')) {
        cmd.pop_back();
    }

    if (cmd == "PING") {
        return "PONG\n";
    }

    if (cmd == "STATUS") {
        auto st = GetStatus();
        std::ostringstream oss;
        oss << "backend=" << hwc_bridge_backend_name(st.backend) << "\n"
            << "drm_ready=" << (st.drm_ready ? 1 : 0) << "\n"
            << "drm_node=" << st.drm_node << "\n"
            << "drm_driver=" << st.drm_driver << "\n"
            << "drm_atomic=" << (st.drm_atomic ? 1 : 0) << "\n"
            << "drm_writeback=" << (st.drm_writeback ? 1 : 0) << "\n"
            << "drm_writeback_connector=" << st.drm_writeback_connector_id << "\n"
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
                << " connected=" << (d.connected ? 1 : 0) << " power=" << (d.power_on ? "ON" : "OFF")
                << "\n";
        }
        if (displays.empty()) {
            oss << "(no displays)\n";
        }
        return oss.str();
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
        int r = poll(&pfd, 1, 500);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) continue;

        int client = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) continue;

        char buf[256]{};
        ssize_t n = read(client, buf, sizeof(buf) - 1);
        if (n > 0) {
            std::string reply = HandleCommand(std::string(buf, static_cast<size_t>(n)));
            (void)write(client, reply.data(), reply.size());
        }
        close(client);
    }
    return 0;
}

void BridgeService::Stop() {
    running_.store(false);
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
        unlink(HWC_DRM_BRIDGE_SOCKET_PATH);
    }
}

}  // namespace harmonia::hwc
