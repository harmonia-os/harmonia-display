#include "gralloc_pool.h"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <hardware/gralloc.h>
#include <hardware/gralloc1.h>
#include <sync/sync.h>
#include <system/graphics.h>
#include <ui/GraphicBufferAllocator.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>

namespace harmonia::hwc {

GrallocPool::~GrallocPool() {
    ReleaseAll();
}

void GrallocPool::ReleaseAll() {
    std::lock_guard<std::mutex> lock(mu_);
    ReleaseAllLocked();
}

void GrallocPool::ReleaseAllLocked() {
    if (!allocated_) return;
    auto& allocator = android::GraphicBufferAllocator::get();
    for (auto& s : slots_) {
        if (s.release_fence_fd >= 0) {
            close(s.release_fence_fd);
            s.release_fence_fd = -1;
        }
        if (s.handle != nullptr) {
            allocator.free(s.handle);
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

    static constexpr uint64_t kUsageCandidates[] = {
            GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_FB | GRALLOC_USAGE_SW_WRITE_OFTEN,
            GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_SW_WRITE_OFTEN,
            GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_SW_WRITE_OFTEN,
            GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_SW_WRITE_OFTEN,
            GRALLOC_USAGE_SW_WRITE_OFTEN,
    };

    auto& allocator = android::GraphicBufferAllocator::get();
    for (uint64_t usage : kUsageCandidates) {
        bool ok = true;
        for (uint32_t i = 0; i < kSlotCount; ++i) {
            buffer_handle_t handle = nullptr;
            uint32_t stride = 0;
            android::status_t st =
                    allocator.allocate(width, height, HAL_PIXEL_FORMAT_RGBA_8888, 1, usage, &handle,
                                       &stride, "hwc-drm-bridge");
            if (st != android::OK || handle == nullptr) {
                ok = false;
                break;
            }
            slots_[i].handle = handle;
            slots_[i].stride_pixels = stride;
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
        // Clean up partial allocation before trying next usage mask.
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
    android::Rect bounds(static_cast<int32_t>(dst_w), static_cast<int32_t>(dst_h));
    auto& mapper = android::GraphicBufferMapper::get();
    android::status_t st = mapper.lock(handle, GRALLOC_USAGE_SW_WRITE_OFTEN, bounds, &vaddr);
    if (st != android::OK || vaddr == nullptr) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc lock failed (err=" << st << ")";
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

    android::base::unique_fd fence;
    st = mapper.unlock(handle, &fence);
    if (st != android::OK) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc unlock failed (err=" << st << ")";
        return false;
    }
    if (out_acquire_fence_fd) {
        *out_acquire_fence_fd = fence.release();
    }
    return true;
}

bool GrallocPool::FillTestPattern(uint32_t slot, uint64_t frame_index, int* out_acquire_fence_fd) {
    if (out_acquire_fence_fd) *out_acquire_fence_fd = -1;
    if (slot >= kSlotCount) return false;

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
    android::Rect bounds(static_cast<int32_t>(w), static_cast<int32_t>(h));
    auto& mapper = android::GraphicBufferMapper::get();
    android::status_t st = mapper.lock(handle, GRALLOC_USAGE_SW_WRITE_OFTEN, bounds, &vaddr);
    if (st != android::OK || vaddr == nullptr) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc lock for test pattern failed (err=" << st << ")";
        return false;
    }

    // SMPTE-style 7 color bars (RGBA8888 little-endian: 0xAABBGGRR) + moving horizontal indicator.
    static constexpr uint32_t kBars[7] = {
            0xFFC0C0C0u,  // gray
            0xFF00C0C0u,  // yellow
            0xFFC0C000u,  // cyan
            0xFF00C000u,  // green
            0xFFC000C0u,  // magenta
            0xFF0000C0u,  // red
            0xFFC00000u,  // blue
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

    android::base::unique_fd fence;
    st = mapper.unlock(handle, &fence);
    if (st != android::OK) {
        LOG(WARNING) << "hwc-drm-bridge: gralloc unlock failed (err=" << st << ")";
        return false;
    }
    if (out_acquire_fence_fd) {
        *out_acquire_fence_fd = fence.release();
    }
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
