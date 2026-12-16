// SPDX-License-Identifier: Apache-2.0
#ifndef MICROPIXEL_RUNTIME_SERVICES_CAMERA_ALBUM_HPP
#define MICROPIXEL_RUNTIME_SERVICES_CAMERA_ALBUM_HPP

#include <cstdint>

#include "abi/micropixel_abi.h"

namespace micropixel::runtime {

class AppStore;

// Crash-safe, copy-on-write persistent photo album stored in a single Host
// reserved BundleFS file (`.camera.album`) on the active App storage medium
// (64 GB microSD on D1001 when mounted, falling back to internal store).
class CameraAlbum final {
   public:
    static constexpr uint32_t kMaxPhotos = MICROPIXEL_CAMERA_PHOTO_LIST_MAX;

    explicit CameraAlbum(AppStore* app_store = nullptr) : app_store_(app_store) {}

    [[nodiscard]] bool available() const { return app_store_ != nullptr; }

    [[nodiscard]] int32_t List(uint8_t* response, uint32_t response_capacity, uint32_t& response_size_out) const;
    [[nodiscard]] int32_t Save(const micropixel_camera_photo_save_request_t& request, const uint8_t* thumb_data,
                               const uint8_t* jpeg_data, micropixel_camera_photo_save_response_t& response_out);
    [[nodiscard]] int32_t Read(uint32_t photo_id, uint8_t part, uint8_t* response, uint32_t response_capacity,
                               uint32_t& response_size_out) const;
    [[nodiscard]] int32_t Delete(uint32_t photo_id);

   private:
    AppStore* app_store_{};
};

}  // namespace micropixel::runtime

#endif
