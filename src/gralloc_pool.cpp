// Direct AIDL IAllocator + Stable-C AIMapper5 implementation of GrallocPool
// without libui dependency.

#include "gralloc_pool.h"

#include <aidl/android/hardware/graphics/allocator/AllocationResult.h>
#include <aidl/android/hardware/graphics/allocator/BufferDescriptorInfo.h>
#include <aidl/android/hardware/graphics/allocator/IAllocator.h>
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android/binder_manager.h>
#include <android/hardware/graphics/mapper/IMapper.h>
#include <dlfcn.h>
#include <sync/sync.h>
#include <unistd.h>
#include <vndksupport/linker.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace harmonia::hwc {

namespace aidl_alloc = aidl::android::hardware::graphics::allocator;
namespace aidl_common = aidl::android::hardware::graphics::common;

namespace {

using LoadIMapperFn = AIMapper_Error (*)(AIMapper**);

AIMapper* GetMapper() {
    static AIMapper* s_mapper = []() -> AIMapper* {
        std::vector<std::string> candidates;
        std::string prop = android::base::GetProperty("ro.hardware.gralloc", "");
        if (!prop.empty()) {
            candidates.push_back("mapper." + prop + ".so");
            candidates.push_back("/vendor/lib64/hw/mapper." + prop + ".so");
        }
        candidates.push_back("mapper.minigbm.so");
        candidates.push_back("/vendor/lib64/hw/mapper.minigbm.so");
        candidates.push_back("mapper.qti.so");
        candidates.push_back("/vendor/lib64/hw/mapper.qti.so");
        candidates.push_back("mapper.default.so");
        candidates.push_back("/vendor/lib64/hw/mapper.default.so");

        for (const auto& name : candidates) {
            void* handle = android_load_sphal_library(name.c_str(), RTLD_LOCAL | RTLD_NOW);
            if (!handle) {
                handle = dlopen(name.c_str(), RTLD_LOCAL | RTLD_NOW);
            }
            if (!handle) continue;
            auto fn = reinterpret_cast<LoadIMapperFn>(dlsym(handle, "AIMapper_loadIMapper"));
            if (!fn) continue;
            AIMapper* mapper = nullptr;
            if (fn(&mapper) == AIMAPPER_ERROR_NONE && mapper != nullptr) {
                LOG(INFO) << "hwc-drm-bridge: loaded AIMapper from " << name
                          << " (version=" << mapper->version << ")";
                return mapper;
            }
        }
        LOG(WARNING) << "hwc-drm-bridge: failed to load AIMapper5 library";
        return nullptr;
    }();
    return s_mapper;
}

std::shared_ptr<aidl_alloc::IAllocator> GetAllocator() {
    static constexpr const char* kInst = "android.hardware.graphics.allocator.IAllocator/default";
    ndk::SpAIBinder binder(AServiceManager_waitForService(kInst));
    if (!binder.get()) {
        LOG(ERROR) << "hwc-drm-bridge: IAllocator service unavailable";
        return nullptr;
    }
    return aidl_alloc::IAllocator::fromBinder(binder);
}

constexpr uint64_t kUsageComposer = static_cast<uint64_t>(aidl_common::BufferUsage::COMPOSER_OVERLAY);
constexpr uint64_t kUsageRender = static_cast<uint64_t>(aidl_common::BufferUsage::GPU_RENDER_TARGET);
constexpr uint64_t kUsageTexture = static_cast<uint64_t>(aidl_common::BufferUsage::GPU_TEXTURE);
constexpr uint64_t kUsageCpuWriteOften = static_cast<uint64_t>(aidl_common::BufferUsage::CPU_WRITE_OFTEN);

}  // namespace

GrallocPool::~GrallocPool() {
    ReleaseAll();
}

void GrallocPool::ReleaseAll() {
    std::lock_guard<std::mutex> lock(mu_);
    ReleaseAllLocked();
}

void GrallocPool::ReleaseAllLocked() {
    if (!allocated_) return;
    AIMapper* mapper = GetMapper();
    for (auto& s : slots_) {
        if (s.release_fence_fd >= 0) {
            close(s.release_fence_fd);
            s.release_fence_fd = -1;
        }
        if (s.handle != nullptr) {
            if (mapper && mapper->v5.freeBuffer) {
                mapper->v5.freeBuffer(s.handle);
            } else {
                native_handle_close(const_cast<native_handle_t*>(s.handle));
                native_handle_delete(const_cast<native_handle_t*>(s.handle));
            }
            s.handle = nullptr;
        }
        s.stride_pixels = 0;
    }
    width_ = 0;
    height_ = 0;
    next_slot_ = 0;
    allocated_ = false;
}

bool GrallocPool::EnsureAllocated(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (allocated_ && width_ == width && height_ == height) {
        return true;
    }

    ReleaseAllLocked();

    auto allocator = GetAllocator();
    if (!allocator) return false;
    AIMapper* mapper = GetMapper();

    static constexpr uint64_t kUsageCandidates[] = {
            kUsageComposer | kUsageRender | kUsageCpuWriteOften,
            kUsageComposer | kUsageCpuWriteOften,
            kUsageTexture | kUsageCpuWriteOften,
            kUsageCpuWriteOften,
    };

    for (uint64_t usage : kUsageCandidates) {
        aidl_alloc::BufferDescriptorInfo info{};
        std::string name = "hwc-drm-bridge";
        info.name.fill(0);
        std::memcpy(info.name.data(), name.data(), std::min(name.size(), info.name.size() - 1));
        info.width = static_cast<int32_t>(width);
        info.height = static_cast<int32_t>(height);
        info.layerCount = 1;
        info.format = aidl_common::PixelFormat::RGBA_8888;
        info.usage = static_cast<aidl_common::BufferUsage>(usage);
        info.reservedSize = 0;

        aidl_alloc::AllocationResult result{};
        auto status = allocator->allocate2(info, static_cast<int32_t>(kSlotCount), &result);
        if (!status.isOk() || result.buffers.size() < kSlotCount) {
            continue;
        }

        bool ok = true;
        for (uint32_t i = 0; i < kSlotCount; ++i) {
            native_handle_t* raw = android::makeFromAidl(result.buffers[i]);
            if (!raw) {
                ok = false;
                break;
            }
            buffer_handle_t imported = nullptr;
            if (mapper && mapper->v5.importBuffer) {
                AIMapper_Error err = mapper->v5.importBuffer(raw, &imported);
                native_handle_close(raw);
                native_handle_delete(raw);
                if (err != AIMAPPER_ERROR_NONE || imported == nullptr) {
                    ok = false;
                    break;
                }
            } else {
                imported = raw;
            }
            slots_[i].handle = imported;
            slots_[i].stride_pixels = static_cast<uint32_t>(result.stride);
            slots_[i].release_fence_fd = -1;
        }
        if (ok) {
            width_ = width;
            height_ = height;
            next_slot_ = 0;
            allocated_ = true;
            LOG(INFO) << "hwc-drm-bridge: allocated " << kSlotCount << " gralloc buffers ("
                      << width << "x" << height << ", stride=" << slots_[0].stride_pixels
                      << ", usage=0x" << std::hex << usage << std::dec << ")";
            return true;
        }
        allocated_ = true;
        ReleaseAllLocked();
    }

    LOG(ERROR) << "hwc-drm-bridge: failed to allocate gralloc buffers (" << width << "x" << height
               << ")";
    return false;
}

bool GrallocPool::IsAllocated() const {
    std::lock_guard<std::mutex> lock(mu_);
    return allocated_;
}

uint32_t GrallocPool::Width() const {
    std::lock_guard<std::mutex> lock(mu_);
    return width_;
}

uint32_t GrallocPool::Height() const {
    std::lock_guard<std::mutex> lock(mu_);
    return height_;
}

bool GrallocPool::AcquireNextSlot(uint32_t* out_slot) {
    if (!out_slot) return false;
    int fence_to_wait = -1;
    uint32_t slot = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!allocated_) return false;
        slot = next_slot_;
        next_slot_ = (next_slot_ + 1) % kSlotCount;
        fence_to_wait = slots_[slot].release_fence_fd;
        slots_[slot].release_fence_fd = -1;
    }
    if (fence_to_wait >= 0) {
        sync_wait(fence_to_wait, 1000);
        close(fence_to_wait);
    }
    *out_slot = slot;
    return true;
}

bool GrallocPool::CopyPixels(uint32_t slot, const uint8_t* src, uint32_t src_stride_bytes,
                             uint32_t width, uint32_t height, bool swap_rb,
                             int* out_acquire_fence_fd) {
    if (out_acquire_fence_fd) *out_acquire_fence_fd = -1;
    if (!src || slot >= kSlotCount) return false;

    AIMapper* mapper = GetMapper();
    if (!mapper || !mapper->v5.lock || !mapper->v5.unlock) return false;

    buffer_handle_t handle = nullptr;
    uint32_t dst_stride_px = 0;
    uint32_t dst_w = 0;
    uint32_t dst_h = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!allocated_ || slots_[slot].handle == nullptr) return false;
        handle = slots_[slot].handle;
        dst_stride_px = slots_[slot].stride_pixels;
        dst_w = width_;
        dst_h = height_;
    }

    void* vaddr = nullptr;
    ARect bounds{0, 0, static_cast<int32_t>(dst_w), static_cast<int32_t>(dst_h)};
    AIMapper_Error err = mapper->v5.lock(handle, kUsageCpuWriteOften, bounds, -1, &vaddr);
    if (err != AIMAPPER_ERROR_NONE || vaddr == nullptr) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc lock failed (err=" << err << ")";
        return false;
    }

    auto* dst = static_cast<uint8_t*>(vaddr);
    const uint32_t copy_w = std::min(width, dst_w);
    const uint32_t copy_h = std::min(height, dst_h);
    const uint32_t dst_stride_bytes = dst_stride_px * 4;

    if (copy_w < dst_w || copy_h < dst_h) {
        std::memset(dst, 0, static_cast<size_t>(dst_stride_bytes) * dst_h);
    }

    for (uint32_t y = 0; y < copy_h; ++y) {
        const uint8_t* srow = src + static_cast<size_t>(y) * src_stride_bytes;
        uint8_t* drow = dst + static_cast<size_t>(y) * dst_stride_bytes;
        if (!swap_rb) {
            std::memcpy(drow, srow, static_cast<size_t>(copy_w) * 4);
        } else {
            for (uint32_t x = 0; x < copy_w; ++x) {
                drow[x * 4 + 0] = srow[x * 4 + 2];
                drow[x * 4 + 1] = srow[x * 4 + 1];
                drow[x * 4 + 2] = srow[x * 4 + 0];
                drow[x * 4 + 3] = 0xFF;
            }
        }
    }

    int fence = -1;
    err = mapper->v5.unlock(handle, &fence);
    if (err != AIMAPPER_ERROR_NONE) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc unlock failed (err=" << err << ")";
        return false;
    }
    if (out_acquire_fence_fd) *out_acquire_fence_fd = fence;
    return true;
}

bool GrallocPool::FillTestPattern(uint32_t slot, uint64_t frame_index, int* out_acquire_fence_fd) {
    if (out_acquire_fence_fd) *out_acquire_fence_fd = -1;
    if (slot >= kSlotCount) return false;

    AIMapper* mapper = GetMapper();
    if (!mapper || !mapper->v5.lock || !mapper->v5.unlock) return false;

    buffer_handle_t handle = nullptr;
    uint32_t dst_stride_px = 0;
    uint32_t w = 0;
    uint32_t h = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!allocated_ || slots_[slot].handle == nullptr) return false;
        handle = slots_[slot].handle;
        dst_stride_px = slots_[slot].stride_pixels;
        w = width_;
        h = height_;
    }

    void* vaddr = nullptr;
    ARect bounds{0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
    AIMapper_Error err = mapper->v5.lock(handle, kUsageCpuWriteOften, bounds, -1, &vaddr);
    if (err != AIMAPPER_ERROR_NONE || vaddr == nullptr) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc lock for test pattern failed (err=" << err << ")";
        return false;
    }

    static constexpr uint32_t kBars[7] = {
            0xFFC0C0C0u, 0xFF00C0C0u, 0xFFC0C000u, 0xFF00C000u,
            0xFFC000C0u, 0xFF0000C0u, 0xFFC00000u,
    };
    const uint32_t bar_y = static_cast<uint32_t>((frame_index * 16) % std::max(1u, h));
    auto* dst = static_cast<uint32_t*>(vaddr);
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t* row = dst + static_cast<size_t>(y) * dst_stride_px;
        bool is_scanline = (y >= bar_y && y < bar_y + 8);
        bool is_border = (y < 4 || y >= h - 4);
        for (uint32_t x = 0; x < w; ++x) {
            if (is_border || x < 4 || x >= w - 4) {
                row[x] = 0xFFFFFFFFu;
            } else if (is_scanline) {
                row[x] = 0xFF101010u;
            } else if (y < (h * 3) / 4) {
                uint32_t idx = std::min(6u, (x * 7u) / std::max(1u, w));
                row[x] = kBars[idx];
            } else {
                uint8_t g = static_cast<uint8_t>((x * 255u) / std::max(1u, w));
                row[x] = 0xFF000000u | (static_cast<uint32_t>(g) << 16) |
                         (static_cast<uint32_t>(g) << 8) | g;
            }
        }
    }

    int fence = -1;
    err = mapper->v5.unlock(handle, &fence);
    if (err != AIMAPPER_ERROR_NONE) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc unlock failed (err=" << err << ")";
        return false;
    }
    if (out_acquire_fence_fd) *out_acquire_fence_fd = fence;
    return true;
}

void GrallocPool::SetReleaseFence(uint32_t slot, int fence_fd) {
    if (slot >= kSlotCount) {
        if (fence_fd >= 0) close(fence_fd);
        return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (slots_[slot].release_fence_fd >= 0) {
        close(slots_[slot].release_fence_fd);
    }
    slots_[slot].release_fence_fd = fence_fd;
}

buffer_handle_t GrallocPool::Handle(uint32_t slot) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!allocated_ || slot >= kSlotCount) return nullptr;
    return slots_[slot].handle;
}

uint32_t GrallocPool::StridePixels(uint32_t slot) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (!allocated_ || slot >= kSlotCount) return 0;
    return slots_[slot].stride_pixels;
}

}  // namespace harmonia::hwc
