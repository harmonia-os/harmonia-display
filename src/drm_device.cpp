#include "drm_device.h"

#include <android-base/logging.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

namespace harmonia::hwc {

namespace {

const char* ConnectorTypeName(uint32_t type) {
    switch (type) {
        case DRM_MODE_CONNECTOR_VGA:         return "VGA";
        case DRM_MODE_CONNECTOR_DVII:        return "DVI-I";
        case DRM_MODE_CONNECTOR_DVID:        return "DVI-D";
        case DRM_MODE_CONNECTOR_HDMIA:       return "HDMI-A";
        case DRM_MODE_CONNECTOR_LVDS:        return "LVDS";
        case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
        case DRM_MODE_CONNECTOR_eDP:         return "eDP";
        case DRM_MODE_CONNECTOR_VIRTUAL:     return "Virtual";
        case DRM_MODE_CONNECTOR_DSI:         return "DSI";
        case DRM_MODE_CONNECTOR_WRITEBACK:   return "Writeback";
        default:                             return "Unknown";
    }
}

int DrmIoctl(int fd, unsigned long req, void* arg) {
    int r;
    do {
        r = ioctl(fd, req, arg);
    } while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r;
}

}  // namespace

DrmDevice::~DrmDevice() {
    Close();
}

void DrmDevice::Close() {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    atomic_supported_ = false;
    writeback_connector_id_ = 0;
    node_path_.clear();
    driver_name_.clear();
    displays_.clear();
}

bool DrmDevice::OpenBestCard() {
    Close();
    for (int i = 0; i < 8; ++i) {
        char path[64];
        std::snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        if (TryOpen(path)) {
            return true;
        }
    }
    LOG(INFO) << "hwc-drm-bridge: no /dev/dri/card* node found";
    return false;
}

bool DrmDevice::TryOpen(const std::string& path) {
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;

    char name_buf[64]{};
    char date_buf[64]{};
    char desc_buf[128]{};
    struct drm_version ver{};
    ver.name_len = sizeof(name_buf) - 1;
    ver.name = name_buf;
    ver.date_len = sizeof(date_buf) - 1;
    ver.date = date_buf;
    ver.desc_len = sizeof(desc_buf) - 1;
    ver.desc = desc_buf;

    if (DrmIoctl(fd, DRM_IOCTL_VERSION, &ver) != 0) {
        close(fd);
        return false;
    }

    fd_ = fd;
    node_path_ = path;
    driver_name_ = name_buf;

    struct drm_set_client_cap cap{};
    cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
    cap.value = 1;
    DrmIoctl(fd_, DRM_IOCTL_SET_CLIENT_CAP, &cap);

    cap.capability = DRM_CLIENT_CAP_ATOMIC;
    cap.value = 1;
    atomic_supported_ = (DrmIoctl(fd_, DRM_IOCTL_SET_CLIENT_CAP, &cap) == 0);

    cap.capability = DRM_CLIENT_CAP_WRITEBACK_CONNECTORS;
    cap.value = 1;
    bool wb_cap = (DrmIoctl(fd_, DRM_IOCTL_SET_CLIENT_CAP, &cap) == 0);

    ProbeResources();

    // Release DRM master so Wayland compositors (Weston/KWin/harmonia-wm) can acquire KMS scanout.
    DrmIoctl(fd_, DRM_IOCTL_DROP_MASTER, nullptr);

    LOG(INFO) << "hwc-drm-bridge: opened " << node_path_ << " (driver=" << driver_name_
              << ", atomic=" << (atomic_supported_ ? 1 : 0) << ", writeback_cap=" << (wb_cap ? 1 : 0)
              << ", writeback_conn=" << writeback_connector_id_
              << ", displays=" << displays_.size() << ")";
    return true;
}

void DrmDevice::ProbeResources() {
    struct drm_mode_card_res res{};
    if (DrmIoctl(fd_, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
        return;
    }

    std::vector<uint32_t> fbs(res.count_fbs);
    std::vector<uint32_t> crtcs(res.count_crtcs);
    std::vector<uint32_t> conns(res.count_connectors);
    std::vector<uint32_t> encs(res.count_encoders);

    res.fb_id_ptr = reinterpret_cast<uint64_t>(fbs.data());
    res.crtc_id_ptr = reinterpret_cast<uint64_t>(crtcs.data());
    res.connector_id_ptr = reinterpret_cast<uint64_t>(conns.data());
    res.encoder_id_ptr = reinterpret_cast<uint64_t>(encs.data());

    if (DrmIoctl(fd_, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
        return;
    }

    for (uint32_t conn_id : conns) {
        struct drm_mode_get_connector conn{};
        conn.connector_id = conn_id;
        if (DrmIoctl(fd_, DRM_IOCTL_MODE_GETCONNECTOR, &conn) != 0) {
            continue;
        }

        if (conn.connector_type == DRM_MODE_CONNECTOR_WRITEBACK) {
            writeback_connector_id_ = conn_id;
        }

        std::vector<struct drm_mode_modeinfo> modes(conn.count_modes);
        std::vector<uint32_t> props(conn.count_props);
        std::vector<uint64_t> prop_vals(conn.count_props);
        std::vector<uint32_t> conn_encs(conn.count_encoders);

        conn.modes_ptr = reinterpret_cast<uint64_t>(modes.data());
        conn.props_ptr = reinterpret_cast<uint64_t>(props.data());
        conn.prop_values_ptr = reinterpret_cast<uint64_t>(prop_vals.data());
        conn.encoders_ptr = reinterpret_cast<uint64_t>(conn_encs.data());

        if (DrmIoctl(fd_, DRM_IOCTL_MODE_GETCONNECTOR, &conn) != 0) {
            continue;
        }

        hwc_bridge_display_info_t info{};
        info.id = conn_id;
        info.connected = (conn.connection == 1);  // DRM_MODE_CONNECTED
        info.power_on = info.connected;
        std::snprintf(info.name, sizeof(info.name), "%s-%u",
                      ConnectorTypeName(conn.connector_type), conn.connector_type_id);

        if (!modes.empty()) {
            const auto* best = &modes[0];
            for (const auto& m : modes) {
                if (m.type & DRM_MODE_TYPE_PREFERRED) {
                    best = &m;
                    break;
                }
            }
            info.width = best->hdisplay;
            info.height = best->vdisplay;
            info.refresh_mhz = best->vrefresh * 1000U;
        }

        displays_.push_back(info);
    }
}

}  // namespace harmonia::hwc
