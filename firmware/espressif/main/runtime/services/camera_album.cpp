// SPDX-License-Identifier: Apache-2.0
#include "runtime/services/camera_album.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <memory>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "psa/crypto.h"
#include "runtime/bundle/app_store.hpp"
#include "runtime/bundle/system_assets.hpp"

namespace micropixel::runtime {
namespace {

constexpr const char* kTag = "camera_album";
constexpr uint32_t kAlbumMagic = 0x4D414350U;  // 'PCAM'
constexpr uint16_t kAlbumVersion = 1U;
constexpr size_t kCopyChunkBytes = 8192U;

struct AlbumHeader final {
    uint32_t magic{};
    uint16_t version{};
    uint16_t count{};
    uint32_t next_photo_id{};
    uint32_t reserved{};
};

static_assert(sizeof(AlbumHeader) == 16U);

struct RecordIndex final {
    micropixel_camera_photo_meta_t meta{};
    uint32_t offset{};
    uint32_t total_bytes{};
};

struct AlbumIndex final {
    AlbumHeader header{};
    std::array<RecordIndex, CameraAlbum::kMaxPhotos> records{};
    uint32_t count{};
    bool has_file{};
    bundlefs_file_t file{};
};

struct HeapFreeDeleter final {
    void operator()(void* ptr) const {
        if (ptr != nullptr) {
            heap_caps_free(ptr);
        }
    }
};

template <typename T>
std::unique_ptr<T, HeapFreeDeleter> AllocObject() {
    void* mem = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem == nullptr) {
        mem = heap_caps_malloc(sizeof(T), MALLOC_CAP_8BIT);
    }
    if (mem == nullptr) {
        return {};
    }
    std::memset(mem, 0, sizeof(T));
    return std::unique_ptr<T, HeapFreeDeleter>(static_cast<T*>(mem));
}

std::unique_ptr<uint8_t, HeapFreeDeleter> AllocBytes(size_t size) {
    void* mem = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mem == nullptr) {
        mem = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }
    return std::unique_ptr<uint8_t, HeapFreeDeleter>(static_cast<uint8_t*>(mem));
}

bool LoadAlbumIndex(BundleStore& store, AlbumIndex& out) {
    out.count = 0U;
    out.has_file = false;
    out.header = AlbumHeader{
        .magic = kAlbumMagic,
        .version = kAlbumVersion,
        .count = 0U,
        .next_photo_id = 1U,
        .reserved = 0U,
    };

    // Rely on BundleStore::Open()'s internal EnsureMountedLocked() instead of
    // calling Mount() unconditionally, which re-scans the entire SD catalog and
    // allocates ~2 MiB of temporary PSRAM on every call.
    bundlefs_file_t file{};
    const bundlefs_error_t open_err = store.Open(kCameraAlbumFile.data(), file);
    if (open_err == BUNDLEFS_ERR_NOT_FOUND) {
        return true;
    }
    if (open_err != BUNDLEFS_OK) {
        ESP_LOGE(kTag, "Open(%s) failed: %d", kCameraAlbumFile.data(), static_cast<int>(open_err));
        return false;
    }

    bundlefs_file_info_t info{};
    if (store.GetFileInfo(file, info) != BUNDLEFS_OK || info.size < sizeof(AlbumHeader)) {
        return true;
    }

    AlbumHeader hdr{};
    if (store.Read(file, 0U, &hdr, sizeof(hdr)) != BUNDLEFS_OK || hdr.magic != kAlbumMagic ||
        hdr.version != kAlbumVersion) {
        return true;
    }

    out.header = hdr;
    if (out.header.next_photo_id == 0U) {
        out.header.next_photo_id = 1U;
    }
    out.has_file = true;
    out.file = file;

    uint32_t offset = sizeof(AlbumHeader);
    const uint32_t max_read = std::min<uint32_t>(hdr.count, CameraAlbum::kMaxPhotos);
    for (uint32_t i = 0U; i < max_read; ++i) {
        if (offset + sizeof(micropixel_camera_photo_meta_t) > info.size) {
            break;
        }
        micropixel_camera_photo_meta_t meta{};
        if (store.Read(file, offset, &meta, sizeof(meta)) != BUNDLEFS_OK) {
            break;
        }
        const uint64_t rec_size = static_cast<uint64_t>(sizeof(meta)) + meta.thumb_bytes + meta.jpeg_bytes;
        if (rec_size > info.size - offset) {
            break;
        }
        out.records[out.count++] = RecordIndex{
            .meta = meta,
            .offset = offset,
            .total_bytes = static_cast<uint32_t>(rec_size),
        };
        offset += static_cast<uint32_t>(rec_size);
    }
    return true;
}

class HashingWriter final {
   public:
    HashingWriter(BundleStore& store, bundlefs_writer_t& writer) : store_(store), writer_(writer) {}
    ~HashingWriter() { (void)psa_hash_abort(&hash_); }

    [[nodiscard]] bool Begin() {
        return psa_crypto_init() == PSA_SUCCESS && psa_hash_setup(&hash_, PSA_ALG_SHA_256) == PSA_SUCCESS;
    }

    [[nodiscard]] bool Write(const void* data, uint32_t size) {
        if (size == 0U) return true;
        if (psa_hash_update(&hash_, static_cast<const uint8_t*>(data), size) != PSA_SUCCESS) {
            return false;
        }
        return store_.Write(writer_, data, size) == BUNDLEFS_OK;
    }

    [[nodiscard]] bool CopyFrom(const bundlefs_file_t& src, uint32_t src_offset, uint32_t size, uint8_t* scratch,
                                size_t scratch_size) {
        uint32_t remaining = size;
        uint32_t pos = src_offset;
        while (remaining > 0U) {
            const uint32_t chunk = std::min<uint32_t>(remaining, static_cast<uint32_t>(scratch_size));
            if (store_.Read(src, pos, scratch, chunk) != BUNDLEFS_OK) {
                return false;
            }
            if (!Write(scratch, chunk)) {
                return false;
            }
            pos += chunk;
            remaining -= chunk;
        }
        return true;
    }

    [[nodiscard]] bool Commit() {
        std::array<uint8_t, BUNDLEFS_SHA256_SIZE> digest{};
        size_t digest_len = 0U;
        if (psa_hash_finish(&hash_, digest.data(), digest.size(), &digest_len) != PSA_SUCCESS ||
            digest_len != digest.size()) {
            return false;
        }
        return store_.Commit(writer_, digest.data()) == BUNDLEFS_OK;
    }

   private:
    BundleStore& store_;
    bundlefs_writer_t& writer_;
    psa_hash_operation_t hash_ = PSA_HASH_OPERATION_INIT;
};

}  // namespace

int32_t CameraAlbum::List(uint8_t* response, uint32_t response_capacity, uint32_t& response_size_out) const {
    response_size_out = 0U;
    if (app_store_ == nullptr) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    constexpr uint32_t kHdrBytes = sizeof(micropixel_camera_photo_list_response_t);
    if (response == nullptr || response_capacity < kHdrBytes) {
        return MICROPIXEL_STATUS_BUFFER_TOO_SMALL;
    }

    auto index = AllocObject<AlbumIndex>();
    if (!index) {
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }
    BundleStore& store = app_store_->app_store();
    if (!LoadAlbumIndex(store, *index)) {
        return MICROPIXEL_STATUS_INTERNAL;
    }

    const uint32_t max_fit = (response_capacity - kHdrBytes) / sizeof(micropixel_camera_photo_meta_t);
    const uint32_t count = std::min<uint32_t>(index->count, max_fit);

    micropixel_camera_photo_list_response_t hdr{};
    hdr.size = sizeof(hdr);
    hdr.count = static_cast<uint16_t>(count);
    hdr.capacity = static_cast<uint16_t>(kMaxPhotos);
    hdr.on_removable_sd = app_store_->split() ? 1U : 0U;
    std::memcpy(response, &hdr, sizeof(hdr));
    for (uint32_t i = 0U; i < count; ++i) {
        std::memcpy(response + kHdrBytes + i * sizeof(micropixel_camera_photo_meta_t), &index->records[i].meta,
                    sizeof(micropixel_camera_photo_meta_t));
    }
    response_size_out = kHdrBytes + count * sizeof(micropixel_camera_photo_meta_t);
    return MICROPIXEL_STATUS_OK;
}

int32_t CameraAlbum::Save(const micropixel_camera_photo_save_request_t& request, const uint8_t* thumb_data,
                          const uint8_t* jpeg_data, micropixel_camera_photo_save_response_t& response_out) {
    response_out = {};
    if (app_store_ == nullptr) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if ((request.thumb_bytes > 0U && thumb_data == nullptr) || (request.jpeg_bytes > 0U && jpeg_data == nullptr) ||
        (request.thumb_bytes == 0U && request.jpeg_bytes == 0U)) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }

    auto index = AllocObject<AlbumIndex>();
    auto scratch = AllocBytes(kCopyChunkBytes);
    if (!index || !scratch) {
        ESP_LOGE(kTag, "Save OOM (spiram free=%u largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }

    BundleStore& store = app_store_->app_store();
    if (!LoadAlbumIndex(store, *index)) {
        return MICROPIXEL_STATUS_INTERNAL;
    }

    const bool on_sd = app_store_->split();
    const uint32_t assigned_id = index->header.next_photo_id;
    const uint32_t keep_old = std::min<uint32_t>(index->count, kMaxPhotos - 1U);

    micropixel_camera_photo_meta_t new_meta{};
    new_meta.photo_id = assigned_id;
    new_meta.jpeg_width = request.jpeg_width;
    new_meta.jpeg_height = request.jpeg_height;
    new_meta.jpeg_bytes = request.jpeg_bytes;
    new_meta.thumb_width = request.thumb_width;
    new_meta.thumb_height = request.thumb_height;
    new_meta.thumb_bytes = request.thumb_bytes;
    new_meta.filter_id = request.filter_id;
    new_meta.flags = static_cast<uint8_t>(request.flags | (on_sd ? MICROPIXEL_CAMERA_PHOTO_FLAG_ON_SD : 0U));
    const std::time_t now_s = std::time(nullptr);
    new_meta.created_unix_s = now_s > 0 ? static_cast<uint64_t>(now_s) : 0U;

    uint64_t total_size =
        sizeof(AlbumHeader) + sizeof(micropixel_camera_photo_meta_t) + request.thumb_bytes + request.jpeg_bytes;
    for (uint32_t i = 0U; i < keep_old; ++i) {
        total_size += index->records[i].total_bytes;
    }
    if (total_size > UINT32_MAX) {
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }

    bundlefs_writer_t writer{};
    const bundlefs_error_t begin_err =
        store.BeginReplace(kCameraAlbumFile.data(), static_cast<uint32_t>(total_size), writer);
    if (begin_err == BUNDLEFS_ERR_NO_SPACE || begin_err == BUNDLEFS_ERR_TOO_MANY_FILES) {
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }
    if (begin_err != BUNDLEFS_OK) {
        ESP_LOGE(kTag, "BeginReplace(%s, %u) failed: %d", kCameraAlbumFile.data(),
                 static_cast<unsigned>(total_size), static_cast<int>(begin_err));
        return MICROPIXEL_STATUS_INTERNAL;
    }

    const AlbumHeader new_hdr{
        .magic = kAlbumMagic,
        .version = kAlbumVersion,
        .count = static_cast<uint16_t>(keep_old + 1U),
        .next_photo_id = assigned_id + 1U,
        .reserved = 0U,
    };

    HashingWriter hw(store, writer);
    bool ok = hw.Begin() && hw.Write(&new_hdr, sizeof(new_hdr)) && hw.Write(&new_meta, sizeof(new_meta)) &&
              hw.Write(thumb_data, request.thumb_bytes) && hw.Write(jpeg_data, request.jpeg_bytes);
    for (uint32_t i = 0U; ok && i < keep_old; ++i) {
        ok = hw.CopyFrom(index->file, index->records[i].offset, index->records[i].total_bytes, scratch.get(),
                         kCopyChunkBytes);
    }
    if (!ok || !hw.Commit()) {
        store.Abort(writer);
        ESP_LOGE(kTag, "failed to commit photo #%u to %s", static_cast<unsigned>(assigned_id),
                 on_sd ? "microSD" : "internal");
        return MICROPIXEL_STATUS_INTERNAL;
    }

    ESP_LOGI(kTag, "saved photo #%u (%ux%u JPEG %u B + thumb %u B) to %s (album=%u photos, %u B)",
             static_cast<unsigned>(assigned_id), static_cast<unsigned>(new_meta.jpeg_width),
             static_cast<unsigned>(new_meta.jpeg_height), static_cast<unsigned>(new_meta.jpeg_bytes),
             static_cast<unsigned>(new_meta.thumb_bytes), on_sd ? "microSD" : "internal",
             static_cast<unsigned>(new_hdr.count), static_cast<unsigned>(total_size));

    response_out.size = sizeof(response_out);
    response_out.on_removable_sd = on_sd ? 1U : 0U;
    response_out.photo_id = assigned_id;
    return MICROPIXEL_STATUS_OK;
}

int32_t CameraAlbum::Read(uint32_t photo_id, uint8_t part, uint8_t* response, uint32_t response_capacity,
                          uint32_t& response_size_out) const {
    response_size_out = 0U;
    if (app_store_ == nullptr) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }
    if (part != MICROPIXEL_CAMERA_PHOTO_PART_THUMB && part != MICROPIXEL_CAMERA_PHOTO_PART_JPEG) {
        return MICROPIXEL_STATUS_INVALID_ARGUMENT;
    }
    constexpr uint32_t kHdrBytes = sizeof(micropixel_camera_photo_read_response_t);
    if (response == nullptr || response_capacity < kHdrBytes) {
        return MICROPIXEL_STATUS_BUFFER_TOO_SMALL;
    }

    auto index = AllocObject<AlbumIndex>();
    if (!index) {
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }
    BundleStore& store = app_store_->app_store();
    if (!LoadAlbumIndex(store, *index)) {
        return MICROPIXEL_STATUS_INTERNAL;
    }

    for (uint32_t i = 0U; i < index->count; ++i) {
        const RecordIndex& rec = index->records[i];
        if (rec.meta.photo_id != photo_id) continue;

        const bool is_thumb = (part == MICROPIXEL_CAMERA_PHOTO_PART_THUMB);
        const uint32_t data_bytes = is_thumb ? rec.meta.thumb_bytes : rec.meta.jpeg_bytes;
        const uint32_t data_offset =
            rec.offset + sizeof(micropixel_camera_photo_meta_t) + (is_thumb ? 0U : rec.meta.thumb_bytes);
        if (data_bytes > response_capacity - kHdrBytes) {
            return MICROPIXEL_STATUS_BUFFER_TOO_SMALL;
        }
        if (data_bytes > 0U && store.Read(index->file, data_offset, response + kHdrBytes, data_bytes) != BUNDLEFS_OK) {
            return MICROPIXEL_STATUS_INTERNAL;
        }
        micropixel_camera_photo_read_response_t hdr{};
        hdr.size = sizeof(hdr);
        hdr.width = is_thumb ? rec.meta.thumb_width : rec.meta.jpeg_width;
        hdr.height = is_thumb ? rec.meta.thumb_height : rec.meta.jpeg_height;
        hdr.part = part;
        hdr.data_bytes = data_bytes;
        std::memcpy(response, &hdr, sizeof(hdr));
        response_size_out = kHdrBytes + data_bytes;
        return MICROPIXEL_STATUS_OK;
    }
    return MICROPIXEL_STATUS_NOT_FOUND;
}

int32_t CameraAlbum::Delete(uint32_t photo_id) {
    if (app_store_ == nullptr) {
        return MICROPIXEL_STATUS_UNSUPPORTED;
    }

    auto index = AllocObject<AlbumIndex>();
    auto scratch = AllocBytes(kCopyChunkBytes);
    if (!index || !scratch) {
        ESP_LOGE(kTag, "Save OOM (spiram free=%u largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)));
        return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
    }

    BundleStore& store = app_store_->app_store();
    if (!LoadAlbumIndex(store, *index)) {
        return MICROPIXEL_STATUS_INTERNAL;
    }

    int found = -1;
    for (uint32_t i = 0U; i < index->count; ++i) {
        if (index->records[i].meta.photo_id == photo_id) {
            found = static_cast<int>(i);
            break;
        }
    }
    if (found < 0) {
        return MICROPIXEL_STATUS_NOT_FOUND;
    }

    if (index->count <= 1U) {
        const bundlefs_error_t rm_err = store.Remove(kCameraAlbumFile.data());
        if (rm_err != BUNDLEFS_OK && rm_err != BUNDLEFS_ERR_NOT_FOUND) {
            return MICROPIXEL_STATUS_INTERNAL;
        }
        ESP_LOGI(kTag, "deleted last photo #%u (album empty)", static_cast<unsigned>(photo_id));
        return MICROPIXEL_STATUS_OK;
    }

    uint64_t total_size = sizeof(AlbumHeader);
    for (uint32_t i = 0U; i < index->count; ++i) {
        if (static_cast<int>(i) == found) continue;
        total_size += index->records[i].total_bytes;
    }

    bundlefs_writer_t writer{};
    const bundlefs_error_t begin_err =
        store.BeginReplace(kCameraAlbumFile.data(), static_cast<uint32_t>(total_size), writer);
    if (begin_err != BUNDLEFS_OK) {
        return MICROPIXEL_STATUS_INTERNAL;
    }

    const AlbumHeader new_hdr{
        .magic = kAlbumMagic,
        .version = kAlbumVersion,
        .count = static_cast<uint16_t>(index->count - 1U),
        .next_photo_id = index->header.next_photo_id,
        .reserved = 0U,
    };

    HashingWriter hw(store, writer);
    bool ok = hw.Begin() && hw.Write(&new_hdr, sizeof(new_hdr));
    for (uint32_t i = 0U; ok && i < index->count; ++i) {
        if (static_cast<int>(i) == found) continue;
        ok = hw.CopyFrom(index->file, index->records[i].offset, index->records[i].total_bytes, scratch.get(),
                         kCopyChunkBytes);
    }
    if (!ok || !hw.Commit()) {
        store.Abort(writer);
        return MICROPIXEL_STATUS_INTERNAL;
    }

    ESP_LOGI(kTag, "deleted photo #%u (%u photos remaining)", static_cast<unsigned>(photo_id),
             static_cast<unsigned>(new_hdr.count));
    return MICROPIXEL_STATUS_OK;
}

}  // namespace micropixel::runtime
