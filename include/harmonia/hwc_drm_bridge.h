#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HWC_DRM_BRIDGE_SOCKET_PATH "/run/hwc-drm-bridge.sock"

typedef enum {
    HWC_BRIDGE_BACKEND_NONE = 0,
    HWC_BRIDGE_BACKEND_AIDL_COMPOSER3 = 1,
    HWC_BRIDGE_BACKEND_HIDL_COMPOSER2 = 2,
    HWC_BRIDGE_BACKEND_DRM_DIRECT = 3,
} hwc_bridge_backend_t;

typedef struct {
    uint64_t id;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t dpi_x;
    uint32_t dpi_y;
    bool connected;
    bool power_on;
    char name[64];
} hwc_bridge_display_info_t;

typedef struct {
    hwc_bridge_backend_t backend;
    bool drm_ready;
    bool drm_atomic;
    bool drm_writeback;
    uint32_t drm_writeback_connector_id;
    uint32_t display_count;
    uint64_t frames_presented;
    char drm_node[64];
    char drm_driver[64];
} hwc_bridge_status_t;

const char* hwc_bridge_backend_name(hwc_bridge_backend_t backend);

/* Query the running hwc-drm-bridged daemon over HWC_DRM_BRIDGE_SOCKET_PATH. */
int hwc_bridge_ctl_request(const char* command, char* out_buf, uint32_t out_cap);

#ifdef __cplusplus
}
#endif
