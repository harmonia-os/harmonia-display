#include <harmonia/hwc_drm_bridge.h>

#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    const char* cmd = "STATUS";
    if (argc >= 2) {
        if (std::strcmp(argv[1], "status") == 0) {
            cmd = "STATUS";
        } else if (std::strcmp(argv[1], "displays") == 0) {
            cmd = "DISPLAYS";
        } else if (std::strcmp(argv[1], "ping") == 0) {
            cmd = "PING";
        } else {
            cmd = argv[1];
        }
    }

    char resp[4096];
    int n = hwc_bridge_ctl_request(cmd, resp, sizeof(resp));
    if (n < 0) {
        std::fprintf(stderr, "hwc-drm-ctl: failed to connect to %s\n", HWC_DRM_BRIDGE_SOCKET_PATH);
        return 1;
    }
    std::fputs(resp, stdout);
    return 0;
}
