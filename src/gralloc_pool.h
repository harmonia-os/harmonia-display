#pragma once

#include <cutils/native_handle.h>

#include <array>
#include <cstdint>
#include <mutex>

namespace harmonia::hwc {

class GrallocPool {
  public:
    static constexpr uint32_t kSlotCount = 3;

    GrallocPool() = default;
    ~GrallocPool();

    GrallocPool(const GrallocPool&) = delete;
    GrallocPool& operator=(const GrallocPool&) = delete;

    bool EnsureAllocated(uint32_t width, uint32_t height);
    void ReleaseAll();

    bool IsAllocated() const;
    uint32_t Width() const;
    uint32_t Height() const;

    bool AcquireNextSlot(uint32_t* out_slot);
    bool CopyPixels(uint32_t slot, const uint8_t* src, uint32_t src_stride_bytes, uint32_t width,
                    uint32_t height, bool swap_rb, int* out_acquire_fence_fd);
    bool FillTestPattern(uint32_t slot, uint64_t frame_index, int* out_acquire_fence_fd);
    void SetReleaseFence(uint32_t slot, int fence_fd);

    buffer_handle_t Handle(uint32_t slot) const;
    uint32_t StridePixels(uint32_t slot) const;

  private:
    struct Slot {
        buffer_handle_t handle = nullptr;
        uint32_t stride_pixels = 0;
        int release_fence_fd = -1;
    };

    void ReleaseAllLocked();

    mutable std::mutex mu_;
    std::array<Slot, kSlotCount> slots_{};
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t next_slot_ = 0;
    bool allocated_ = false;
};

}  // namespace harmonia::hwc
