#include "bridge_service.h"

#include <android-base/logging.h>
#include <android/binder_process.h>

#include <csignal>

namespace {

harmonia::hwc::BridgeService* g_service = nullptr;

void HandleSignal(int /*sig*/) {
    if (g_service) {
        g_service->Stop();
    }
}

}  // namespace

int main(int /*argc*/, char** argv) {
    android::base::InitLogging(argv, android::base::KernelLogger);
    ABinderProcess_setThreadPoolMaxThreadCount(2);
    ABinderProcess_startThreadPool();

    harmonia::hwc::BridgeService service;
    g_service = &service;
    std::signal(SIGTERM, HandleSignal);
    std::signal(SIGINT, HandleSignal);

    if (!service.Initialize()) {
        LOG(ERROR) << "hwc-drm-bridged: initialization failed";
        return 1;
    }

    int rc = service.RunControlLoop();
    g_service = nullptr;
    return rc;
}
