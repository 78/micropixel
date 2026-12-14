// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string_view>

extern "C" {
#include "bflb_flash.h"
#include "bflb_mtd.h"
}
#include "nvs.h"
#include "runtime/services/app_storage.hpp"
#include "storage.hpp"

namespace {
constexpr unsigned kSector = 4096;
using Partition = std::array<uint8_t, 8 * kSector>;
Partition appstore;
Partition media;
bool fail_read{}, fail_blank_scan{}, fail_write{}, fail_erase{};
unsigned erase_calls{}, write_calls{};

bool Locate(uint32_t& addr, uint32_t size, Partition*& partition) {
    partition = addr >= appstore.size() ? &media : &appstore;
    if (partition == &media) addr -= appstore.size();
    return addr <= partition->size() && size <= partition->size() - addr;
}

void Save(const char* name, uint32_t score) {
    nvs_handle_t h{};
    assert(nvs_open_from_partition("runtime_nvs", name, NVS_READWRITE, &h) == ESP_OK);
    assert(nvs_set_u32(h, "score", score) == ESP_OK);
    nvs_close(h);
}

void CheckScore(const char* name, uint32_t expected) {
    nvs_handle_t h{};
    assert(nvs_open_from_partition("runtime_nvs", name, NVS_READONLY, &h) == ESP_OK);
    uint32_t score{};
    assert(nvs_get_u32(h, "score", &score) == ESP_OK && score == expected);
    nvs_close(h);
}
}  // namespace

extern "C" {
int bflb_mtd_open(const char* name, bflb_mtd_handle_t* handle, unsigned int) {
    if (std::strcmp(name, "appstore") == 0)
        *handle = &appstore;
    else if (std::strcmp(name, "media") == 0)
        *handle = &media;
    else
        return -1;
    return 0;
}

int bflb_mtd_close(bflb_mtd_handle_t) { return 0; }

int bflb_mtd_info(bflb_mtd_handle_t handle, bflb_mtd_info_t* info) {
    info->offset = handle == &media ? appstore.size() : 0;
    info->size = media.size();
    return 0;
}

int bflb_flash_read(uint32_t offset, uint8_t* data, uint32_t size) {
    Partition* partition{};
    if (fail_read || !Locate(offset, size, partition)) return -1;
    if (fail_blank_scan && partition == &media && offset == media.size() - 256 && size == 256) return -1;
    std::copy_n(partition->data() + offset, size, data);
    return 0;
}

int bflb_flash_write(uint32_t offset, uint8_t* data, uint32_t size) {
    ++write_calls;
    Partition* partition{};
    if (fail_write || !Locate(offset, size, partition)) return -1;
    for (unsigned i = 0; i < size; ++i) {
        if (((*partition)[offset + i] & data[i]) != data[i]) return -1;
    }
    std::copy_n(data, size, partition->data() + offset);
    return 0;
}

int bflb_flash_erase(uint32_t offset, uint32_t size) {
    ++erase_calls;
    Partition* partition{};
    if (fail_erase || !Locate(offset, size, partition) || offset % kSector || size % kSector) return -1;
    std::fill_n(partition->data() + offset, size, UINT8_MAX);
    return 0;
}
}

int main(int argc, char** argv) {
    assert(argc == 3);
    const std::string_view mode = argv[1];
    appstore.fill(UINT8_MAX);
    media.fill(UINT8_MAX);
    if (mode == "foreign") {
        media.back() = 0x42;
        const auto before = media;
        assert(!mpx_port::InitializeKv());
        assert(media == before);
        return 0;
    }
    if (mode == "read-failure") {
        fail_read = true;
        assert(!mpx_port::InitializeKv());
        assert(std::all_of(media.begin(), media.end(), [](auto byte) { return byte == UINT8_MAX; }));
        fail_read = false;
        fail_blank_scan = true;
        assert(!mpx_port::InitializeKv());
        assert(erase_calls == 0 && write_calls == 0);
        fail_blank_scan = false;
        assert(mpx_port::InitializeKv());
        return 0;
    }

    using Error = micropixel::device::BlockStorageError;
    mpx_port::FlashStorage flash;
    const std::array<uint8_t, 3> bundle{0x12, 0x34, 0x56};
    std::array<uint8_t, 3> data{};
    assert(flash.Read(0, data) == std::unexpected(Error::kUnavailable));
    assert(flash.Initialize());
    assert(flash.geometry().size_bytes == appstore.size());
    assert(flash.Read(UINT64_MAX, data) == std::unexpected(Error::kInvalidArgument));
    assert(flash.Program(appstore.size() - 1, bundle) == std::unexpected(Error::kInvalidArgument));
    assert(flash.Erase(1, kSector) == std::unexpected(Error::kInvalidArgument));
    fail_read = true;
    assert(flash.Read(0, data) == std::unexpected(Error::kIo));
    fail_read = false;
    fail_write = true;
    assert(flash.Program(0, bundle) == std::unexpected(Error::kIo));
    fail_write = false;
    fail_erase = true;
    assert(flash.Erase(0, kSector) == std::unexpected(Error::kIo));
    fail_erase = false;

    constexpr auto app_id = "org.micropixel.flash-test";
    char name[NVS_NS_NAME_MAX_SIZE]{};
    assert(micropixel::runtime::AppStorageNamespace(app_id, name));
    nvs_handle_t handle{};
    if (mode == "write") {
        assert(mpx_port::InitializeKv());
        assert(flash.Erase(0, kSector));
        assert(flash.Program(13, bundle));
        assert(nvs_open_from_partition("runtime_nvs", name, NVS_READWRITE, &handle) == ESP_OK);
        assert(nvs_set_u32(handle, "counter", 2) == ESP_OK);
        assert(nvs_set_u32(handle, "counter", 17) == ESP_OK);
        assert(nvs_set_blob(handle, "data", bundle.data(), bundle.size()) == ESP_OK);
        assert(nvs_commit(handle) == ESP_OK);
        nvs_close(handle);
        Save("survivor", 154);
        const auto baseline = micropixel::runtime::ReadAppStorageUsage();
        assert(baseline);
        for (unsigned i = 0; i < 20; ++i) {
            char removable[16];
            std::snprintf(removable, sizeof(removable), "game-%u", i);
            Save(removable, i);
            assert(micropixel::runtime::EraseAppStorage(removable) == ESP_OK);
            assert(micropixel::runtime::EraseAppStorage(removable) == ESP_OK);
            const auto usage = micropixel::runtime::ReadAppStorageUsage();
            assert(usage && usage->used_bytes == baseline->used_bytes);
            CheckScore("survivor", 154);
        }
        std::ofstream state(argv[2], std::ios::binary);
        state.write(reinterpret_cast<const char*>(appstore.data()), appstore.size());
        state.write(reinterpret_cast<const char*>(media.data()), media.size());
        state.close();
        assert(state);
    } else {
        assert(mode == "read");
        std::ifstream state(argv[2], std::ios::binary);
        state.read(reinterpret_cast<char*>(appstore.data()), appstore.size());
        state.read(reinterpret_cast<char*>(media.data()), media.size());
        assert(state);
        assert(flash.Read(13, data) && data == bundle);
        assert(mpx_port::InitializeKv());
        assert(nvs_open_from_partition("runtime_nvs", name, NVS_READONLY, &handle) == ESP_OK);
        uint32_t counter = 0;
        assert(nvs_get_u32(handle, "counter", &counter) == ESP_OK && counter == 17);
        size_t size = 0;
        assert(nvs_get_blob(handle, "data", nullptr, &size) == ESP_OK && size == bundle.size());
        data.fill(0);
        assert(nvs_get_blob(handle, "data", data.data(), &size) == ESP_OK && data == bundle);
        assert(nvs_set_u32(handle, "counter", 18) == ESP_ERR_INVALID_STATE);
        nvs_close(handle);
        assert(micropixel::runtime::EraseAppStorage(app_id) == ESP_OK);
        assert(nvs_open_from_partition("runtime_nvs", name, NVS_READONLY, &handle) == ESP_ERR_NVS_NOT_FOUND);
        CheckScore("survivor", 154);
        Save("after-remount", 200);
        CheckScore("after-remount", 200);
    }
}
