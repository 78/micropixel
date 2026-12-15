// SPDX-License-Identifier: Apache-2.0
#ifndef MICROPIXEL_DEVICE_CAMERA_HPP
#define MICROPIXEL_DEVICE_CAMERA_HPP

#include <cstddef>
#include <cstdint>
#include <utility>

#include "abi/micropixel_abi.h"

namespace micropixel::device {

struct CameraInfo final {
    bool available{};
    uint16_t sensor_width{};
    uint16_t sensor_height{};
    uint16_t default_preview_width{};
    uint16_t default_preview_height{};
};

// Move-only buffer holding an encoded JPEG frame allocated by the Platform
// camera controller. Uses an explicit release hook so Device stays free of
// platform memory headers.
class CameraJpegBuffer final {
   public:
    using ReleaseFn = void (*)(void*);

    CameraJpegBuffer() = default;
    CameraJpegBuffer(uint8_t* data, size_t size, uint16_t width, uint16_t height, ReleaseFn release)
        : data_(data), size_(size), width_(width), height_(height), release_(release) {}
    CameraJpegBuffer(const CameraJpegBuffer&) = delete;
    CameraJpegBuffer& operator=(const CameraJpegBuffer&) = delete;

    CameraJpegBuffer(CameraJpegBuffer&& other) noexcept
        : data_(std::exchange(other.data_, nullptr)),
          size_(std::exchange(other.size_, 0U)),
          width_(std::exchange(other.width_, 0U)),
          height_(std::exchange(other.height_, 0U)),
          release_(std::exchange(other.release_, nullptr)) {}

    CameraJpegBuffer& operator=(CameraJpegBuffer&& other) noexcept {
        if (this != &other) {
            Reset();
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0U);
            width_ = std::exchange(other.width_, 0U);
            height_ = std::exchange(other.height_, 0U);
            release_ = std::exchange(other.release_, nullptr);
        }
        return *this;
    }

    ~CameraJpegBuffer() { Reset(); }

    void Reset() {
        if (data_ != nullptr && release_ != nullptr) {
            release_(data_);
        }
        data_ = nullptr;
        size_ = 0U;
        width_ = 0U;
        height_ = 0U;
        release_ = nullptr;
    }

    [[nodiscard]] const uint8_t* data() const { return data_; }
    [[nodiscard]] size_t size() const { return size_; }
    [[nodiscard]] uint16_t width() const { return width_; }
    [[nodiscard]] uint16_t height() const { return height_; }
    [[nodiscard]] bool empty() const { return data_ == nullptr || size_ == 0U; }

   private:
    uint8_t* data_{};
    size_t size_{};
    uint16_t width_{};
    uint16_t height_{};
    ReleaseFn release_{};
};

// Platform-owned camera capture and preview contract consumed by Runtime via
// DeviceServices. Boards without a camera receive UnavailableCamera.
class Camera {
   public:
    virtual ~Camera() = default;
    Camera(const Camera&) = delete;
    Camera& operator=(const Camera&) = delete;

    [[nodiscard]] virtual bool Available() const = 0;
    [[nodiscard]] virtual int32_t GetInfo(CameraInfo& info_out) const = 0;
    // Starts live streaming configured for preview frames of at most
    // target_width x target_height (little-endian RGB565).
    [[nodiscard]] virtual int32_t StartPreview(uint16_t target_width, uint16_t target_height) = 0;
    // Copies the newest preview frame into dst_rgb565_le (little-endian RGB565,
    // tightly packed stride = out_width * 2).
    [[nodiscard]] virtual int32_t CapturePreviewRgb565(uint8_t* dst_rgb565_le, size_t dst_capacity,
                                                       uint16_t& out_width, uint16_t& out_height,
                                                       uint32_t timeout_ms) = 0;
    virtual void StopPreview() = 0;
    // Captures a single still JPEG at the requested dimensions. May reuse an
    // active stream or transiently open/close the hardware pipeline.
    [[nodiscard]] virtual int32_t CaptureJpeg(uint16_t target_width, uint16_t target_height, uint8_t quality,
                                              uint32_t timeout_ms, CameraJpegBuffer& jpeg_out) = 0;

   protected:
    Camera() = default;
};

}  // namespace micropixel::device

#endif
