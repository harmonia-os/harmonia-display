#include <harmonia/hwc_drm_bridge.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

void PrintUsage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [--socket PATH] <command> [args...]\n"
                 "Commands:\n"
                 "  ping\n"
                 "  status\n"
                 "  displays\n"
                 "  modes [display_id]\n"
                 "  power <display_id> <on|off|doze|doze_suspend>\n"
                 "  brightness <display_id> <0.0-1.0>\n"
                 "  mode <display_id> <config_id>\n"
                 "  vsync <display_id> <on|off>\n"
                 "  test-frame [display_id]\n"
                 "  pump <start|stop>\n",
                 prog);
}

std::string NormalizeVerb(const char* verb) {
    if (std::strcmp(verb, "status") == 0) return "STATUS";
    if (std::strcmp(verb, "displays") == 0) return "DISPLAYS";
    if (std::strcmp(verb, "modes") == 0) return "MODES";
    if (std::strcmp(verb, "ping") == 0) return "PING";
    if (std::strcmp(verb, "power") == 0) return "POWER";
    if (std::strcmp(verb, "brightness") == 0) return "BRIGHTNESS";
    if (std::strcmp(verb, "mode") == 0) return "MODE";
    if (std::strcmp(verb, "vsync") == 0) return "VSYNC";
    if (std::strcmp(verb, "test-frame") == 0) return "TEST_FRAME";
    if (std::strcmp(verb, "pump") == 0) return "PUMP";
    return verb;
}

}  // namespace

int main(int argc, char** argv) {
    const char* socket_path = nullptr;
    int argi = 1;

    while (argi < argc) {
        if ((std::strcmp(argv[argi], "--socket") == 0 || std::strcmp(argv[argi], "-s") == 0) &&
            argi + 1 < argc) {
            socket_path = argv[argi + 1];
            argi += 2;
        } else if (std::strcmp(argv[argi], "--help") == 0 || std::strcmp(argv[argi], "-h") == 0) {
            PrintUsage(argv[0]);
            return 0;
        } else {
            break;
        }
    }

    std::string cmd = "STATUS";
    if (argi < argc) {
        cmd = NormalizeVerb(argv[argi++]);
        for (; argi < argc; ++argi) {
            cmd.push_back(' ');
            cmd.append(argv[argi]);
        }
    }

    char resp[8192];
    int n = hwc_bridge_ctl_request_at(socket_path, cmd.c_str(), resp, sizeof(resp));
    if (n < 0) {
        const char* used = socket_path ? socket_path : hwc_bridge_default_socket_path();
        std::fprintf(stderr, "hwc-drm-ctl: failed to connect to %s\n", used);
        return 1;
    }
    std::fputs(resp, stdout);
    return (std::strncmp(resp, "ERR ", 4) == 0) ? 1 : 0;
}
