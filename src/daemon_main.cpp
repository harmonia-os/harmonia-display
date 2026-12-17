#include "bridge_service.h"

#include <android-base/logging.h>
#include <android/binder_process.h>
#include <hidl/HidlTransportSupport.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

harmonia::hwc::BridgeService* g_service = nullptr;

void HandleSignal(int /*sig*/) {
    if (g_service) {
        g_service->RequestStop();
    }
}

void PrintUsage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [--socket PATH] [--wait-hwc-ms MS] [--auto-pump] [--foreground]\n",
                 prog);
}

}  // namespace

int main(int argc, char** argv) {
    harmonia::hwc::BridgeOptions opts;
    bool foreground = false;

    for (int i = 1; i < argc; ++i) {
        if ((std::strcmp(argv[i], "--socket") == 0 || std::strcmp(argv[i], "-s") == 0) &&
            i + 1 < argc) {
            opts.socket_path = argv[++i];
        } else if (std::strcmp(argv[i], "--wait-hwc-ms") == 0 && i + 1 < argc) {
            opts.wait_hwc_ms = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--auto-pump") == 0) {
            opts.auto_pump = true;
        } else if (std::strcmp(argv[i], "--foreground") == 0 || std::strcmp(argv[i], "-f") == 0) {
            foreground = true;
        } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            PrintUsage(argv[0]);
            return 0;
        } else {
            PrintUsage(argv[0]);
            return 1;
        }
    }

    if (foreground) {
        android::base::InitLogging(argv, android::base::StderrLogger);
    } else {
        android::base::InitLogging(argv, android::base::KernelLogger);
    }

    ABinderProcess_setThreadPoolMaxThreadCount(4);
    ABinderProcess_startThreadPool();
    android::hardware::configureRpcThreadpool(2, false /* callerWillJoin */);

    harmonia::hwc::BridgeService service;
    g_service = &service;
    std::signal(SIGTERM, HandleSignal);
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGPIPE, SIG_IGN);

    if (!service.Initialize(opts)) {
        LOG(ERROR) << "hwc-drm-bridged: initialization failed";
        g_service = nullptr;
        return 1;
    }

    int rc = service.RunControlLoop();
    g_service = nullptr;
    return rc;
}
