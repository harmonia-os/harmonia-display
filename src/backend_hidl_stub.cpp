#include "backend.h"

namespace harmonia::hwc {

std::unique_ptr<IHwcBackend> CreateHidlComposerBackend() {
    return nullptr;
}

}  // namespace harmonia::hwc
