#include "drm_device.h"

#include <android-base/logging.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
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

void CloseProbe(int fd) {
    if (fd >= 0) close(fd);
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
    crtcs_.clear();
    displays_.clear();
}

void DrmDevice::Adopt(ProbeResult&& res) {
    Close();
    fd_ = res.fd;
    res.fd = -1;
    atomic_supported_ = res.atomic;
    writeback_connector_id_ = res.wb_conn_id;
    node_path_ = std::move(res.node_path);
    driver_name_ = std::move(res.driver_name);
    crtcs_ = std::move(res.crtcs);
    displays_ = std::move(res.displays);

    // Release DRM master so Wayland compositors (Sway/wlroots) can acquire KMS scanout.
    DrmIoctl(fd_, DRM_IOCTL_DROP_MASTER, nullptr);

    LOG(INFO) << "hwc-drm-bridge: opened " << node_path_ << " (driver=" << driver_name_
              << ", atomic=" << (atomic_supported_ ? 1 : 0)
              << ", writeback_conn=" << writeback_connector_id_ << ", crtcs=" << crtcs_.size()
              << ", displays=" << displays_.size() << ")";
}

bool DrmDevice::OpenBestCard() {
    Close();

    if (const char* override_card = std::getenv("HWC_DRM_CARD");
        override_card != nullptr && override_card[0] != '\0') {
        ProbeResult res;
        if (ProbeCard(override_card, &res)) {
            Adopt(std::move(res));
            return true;
        }
        LOG(WARNING) << "hwc-drm-bridge: HWC_DRM_CARD=" << override_card << " could not be opened";
    }

    ProbeResult best;
    int best_score = -1;

    for (int i = 0; i < 8; ++i) {
        char path[64];
        std::snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        ProbeResult cand;
        if (!ProbeCard(path, &cand)) continue;

        int score = 0;
        if (cand.driver_name == "vkms") score += 100;
        if (cand.wb_conn_id != 0) score += 50;
        if (cand.atomic) score += 10;
        if (!cand.displays.empty()) score += 5;

        if (score > best_score) {
            CloseProbe(best.fd);
            best = std::move(cand);
            best_score = score;
        } else {
            CloseProbe(cand.fd);
        }
    }

    if (best.fd >= 0) {
        Adopt(std::move(best));
        return true;
    }

    LOG(INFO) << "hwc-drm-bridge: no /dev/dri/card* node found";
    return false;
}

bool DrmDevice::ProbeCard(const std::string& path, ProbeResult* out) {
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

    struct drm_set_client_cap cap{};
    cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
    cap.value = 1;
    DrmIoctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);

    cap.capability = DRM_CLIENT_CAP_ATOMIC;
    cap.value = 1;
    bool atomic = (DrmIoctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) == 0);

    cap.capability = DRM_CLIENT_CAP_WRITEBACK_CONNECTORS;
    cap.value = 1;
    bool wb_cap = (DrmIoctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap) == 0);

    out->fd = fd;
    out->node_path = path;
    out->driver_name = name_buf;
    out->atomic = atomic;
    out->wb_cap = wb_cap;
    out->wb_conn_id = 0;

    struct drm_mode_card_res res{};
    if (DrmIoctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
        return true;
    }

    std::vector<uint32_t> fbs(res.count_fbs);
    std::vector<uint32_t> crtcs(res.count_crtcs);
    std::vector<uint32_t> conns(res.count_connectors);
    std::vector<uint32_t> encs(res.count_encoders);

    res.fb_id_ptr = reinterpret_cast<uint64_t>(fbs.data());
    res.crtc_id_ptr = reinterpret_cast<uint64_t>(crtcs.data());
    res.connector_id_ptr = reinterpret_cast<uint64_t>(conns.data());
    res.encoder_id_ptr = reinterpret_cast<uint64_t>(encs.data());

    if (DrmIoctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
        return true;
    }

    out->crtcs = crtcs;

    for (uint32_t conn_id : conns) {
        struct drm_mode_get_connector conn{};
        conn.connector_id = conn_id;
        if (DrmIoctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) != 0) {
            continue;
        }

        if (conn.connector_type == DRM_MODE_CONNECTOR_WRITEBACK) {
            out->wb_conn_id = conn_id;
        }

        std::vector<struct drm_mode_modeinfo> modes(conn.count_modes);
        std::vector<uint32_t> props(conn.count_props);
        std::vector<uint64_t> prop_vals(conn.count_props);
        std::vector<uint32_t> conn_encs(conn.count_encoders);

        conn.modes_ptr = reinterpret_cast<uint64_t>(modes.data());
        conn.props_ptr = reinterpret_cast<uint64_t>(props.data());
        conn.prop_values_ptr = reinterpret_cast<uint64_t>(prop_vals.data());
        conn.encoders_ptr = reinterpret_cast<uint64_t>(conn_encs.data());

        if (DrmIoctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) != 0) {
            continue;
        }

        hwc_bridge_display_info_t info{};
        info.id = conn_id;
        info.connected = (conn.connection == 1);  // DRM_MODE_CONNECTED
        info.power_on = info.connected;
        info.power_mode = info.connected ? HWC_BRIDGE_POWER_ON : HWC_BRIDGE_POWER_OFF;
        info.brightness = -1.0f;
        info.mode_count = static_cast<uint32_t>(modes.size());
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

        out->displays.push_back(info);
    }
    return true;
}

bool DrmDevice::CaptureActiveScanout(std::vector<uint8_t>* out_pixels, uint32_t* out_width,
                                     uint32_t* out_height, uint32_t* out_stride_bytes,
                                     bool* out_swap_rb, uint32_t* out_fb_id) {
    if (fd_ < 0 || !out_pixels || !out_width || !out_height || !out_stride_bytes || !out_swap_rb ||
        !out_fb_id) {
        return false;
    }

    for (uint32_t crtc_id : crtcs_) {
        struct drm_mode_crtc crtc{};
        crtc.crtc_id = crtc_id;
        if (DrmIoctl(fd_, DRM_IOCTL_MODE_GETCRTC, &crtc) != 0 || crtc.fb_id == 0) {
            continue;
        }

        struct drm_mode_fb_cmd2 fb2{};
        fb2.fb_id = crtc.fb_id;
        uint32_t handle = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t pitch = 0;
        bool swap_rb = true;

        if (DrmIoctl(fd_, DRM_IOCTL_MODE_GETFB2, &fb2) == 0 && fb2.handles[0] != 0) {
            handle = fb2.handles[0];
            width = fb2.width;
            height = fb2.height;
            pitch = fb2.pitches[0];
            swap_rb = (fb2.pixel_format == DRM_FORMAT_XRGB8888 ||
                       fb2.pixel_format == DRM_FORMAT_ARGB8888);
        } else {
            struct drm_mode_fb_cmd fb{};
            fb.fb_id = crtc.fb_id;
            if (DrmIoctl(fd_, DRM_IOCTL_MODE_GETFB, &fb) != 0 || fb.handle == 0 || fb.bpp != 32) {
                continue;
            }
            handle = fb.handle;
            width = fb.width;
            height = fb.height;
            pitch = fb.pitch;
            swap_rb = true;
        }

        if (width == 0 || height == 0 || pitch < width * 4) {
            struct drm_gem_close gc{};
            gc.handle = handle;
            DrmIoctl(fd_, DRM_IOCTL_GEM_CLOSE, &gc);
            continue;
        }

        struct drm_prime_handle prime{};
        prime.handle = handle;
        prime.flags = O_CLOEXEC;
        bool ok = false;
        if (DrmIoctl(fd_, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0 && prime.fd >= 0) {
            const size_t size = static_cast<size_t>(pitch) * height;
            void* map = mmap(nullptr, size, PROT_READ, MAP_SHARED, prime.fd, 0);
            if (map != MAP_FAILED) {
                struct dma_buf_sync sync{};
                sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
                (void)ioctl(prime.fd, DMA_BUF_IOCTL_SYNC, &sync);

                out_pixels->resize(size);
                std::memcpy(out_pixels->data(), map, size);

                sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                (void)ioctl(prime.fd, DMA_BUF_IOCTL_SYNC, &sync);

                munmap(map, size);
                *out_width = width;
                *out_height = height;
                *out_stride_bytes = pitch;
                *out_swap_rb = swap_rb;
                *out_fb_id = crtc.fb_id;
                ok = true;
            }
            close(prime.fd);
        }

        struct drm_gem_close gc{};
        gc.handle = handle;
        DrmIoctl(fd_, DRM_IOCTL_GEM_CLOSE, &gc);

        if (ok) return true;
    }
    return false;
}

}  // namespace harmonia::hwc
