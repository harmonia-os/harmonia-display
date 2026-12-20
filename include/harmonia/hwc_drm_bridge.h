#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HWC_DRM_BRIDGE_SOCKET_PATH "/run/harmonia-display.sock"
#define HWC_DRM_BRIDGE_FALLBACK_SOCKET_PATH "/dev/socket/harmonia-display.sock"
#define HWC_DRM_BRIDGE_SOCKET_ENV "HWC_DRM_BRIDGE_SOCKET"

typedef enum {
    HWC_BRIDGE_BACKEND_NONE = 0,
    HWC_BRIDGE_BACKEND_AIDL_COMPOSER3 = 1,
    HWC_BRIDGE_BACKEND_HIDL_COMPOSER2 = 2,
    HWC_BRIDGE_BACKEND_DRM_DIRECT = 3,
} hwc_bridge_backend_t;

typedef enum {
    HWC_BRIDGE_POWER_OFF = 0,
    HWC_BRIDGE_POWER_ON = 1,
    HWC_BRIDGE_POWER_DOZE = 2,
    HWC_BRIDGE_POWER_DOZE_SUSPEND = 3,
} hwc_bridge_power_mode_t;

typedef struct {
    int32_t config_id;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t dpi_x;
    uint32_t dpi_y;
} hwc_bridge_mode_info_t;

typedef struct {
    uint64_t id;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t dpi_x;
    uint32_t dpi_y;
    int32_t active_config;
    uint32_t mode_count;
    bool connected;
    bool power_on;
    hwc_bridge_power_mode_t power_mode;
    bool vsync_enabled;
    float brightness;
    uint64_t vsync_count;
    char name[64];
} hwc_bridge_display_info_t;

typedef struct {
    hwc_bridge_backend_t backend;
    bool drm_ready;
    bool drm_atomic;
    bool drm_writeback;
    bool gralloc_ready;
    bool pump_running;
    uint32_t drm_writeback_connector_id;
    uint32_t display_count;
    uint64_t frames_presented;
    char drm_node[64];
    char drm_driver[64];
    char socket_path[128];
} hwc_bridge_status_t;

const char* hwc_bridge_backend_name(hwc_bridge_backend_t backend);
const char* hwc_bridge_power_mode_name(hwc_bridge_power_mode_t mode);
const char* hwc_bridge_default_socket_path(void);

/* Query the running hwc-drm-bridged daemon over the resolved socket path. */
int hwc_bridge_ctl_request(const char* command, char* out_buf, uint32_t out_cap);
int hwc_bridge_ctl_request_at(const char* socket_path, const char* command, char* out_buf,
                              uint32_t out_cap);

#ifdef __cplusplus
}
#endif
