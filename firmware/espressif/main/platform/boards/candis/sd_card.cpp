// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/sd_card.hpp"

#include <cstring>
#include <limits>

#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/boards/candis/board_config.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_sdcard";
// Working buffer for erase fills and unaligned reads: eight 4 KiB chunks keep the
// command count low without holding a large block in internal RAM.
constexpr size_t kWorkspaceBytes = 32U * 1024U;
constexpr uint32_t kBytesPerMegabyte = 1024U * 1024U;
// A transfer that is still running when the Dock is pulled off either fails quickly or
// has already been torn down by the host: this bounds the wait before the slot goes.
constexpr uint32_t kDrainTimeoutMs = 2000U;

// The card's identification register: manufacturer, OEM, name, revision, serial and
// date. Two cards with the same CID are the same medium for every purpose here.
bool SameCard(const sdmmc_cid_t& a, const sdmmc_cid_t& b) {
    return a.mfg_id == b.mfg_id && a.oem_id == b.oem_id && a.revision == b.revision && a.serial == b.serial &&
           a.date == b.date && std::memcmp(a.name, b.name, sizeof(a.name)) == 0;
}

}  // namespace

sdmmc_card_t* SdCard::SectorLink::AcquireCard() const {
    // Join the drain before reading the binding. Once Unbind clears it, a new
    // caller either sees no card or acquires the fully initialized replacement.
    in_flight_.fetch_add(1U);
    sdmmc_card_t* card = card_.load();
    if (card == nullptr) {
        ReleaseCard();
    }
    return card;
}

uint32_t SdCard::SectorLink::sector_size() const {
    const sdmmc_card_t* card = AcquireCard();
    if (card == nullptr) {
        return 0U;
    }
    const auto size = static_cast<uint32_t>(card->csd.sector_size);
    ReleaseCard();
    return size;
}

uint64_t SdCard::SectorLink::sector_count() const {
    const sdmmc_card_t* card = AcquireCard();
    if (card == nullptr) {
        return 0U;
    }
    const auto count = static_cast<uint64_t>(card->csd.capacity);
    ReleaseCard();
    return count;
}

bool SdCard::SectorLink::ReadSectors(uint64_t first_sector, size_t count, uint8_t* destination) {
    if (first_sector > std::numeric_limits<size_t>::max()) {
        return false;
    }
    sdmmc_card_t* card = AcquireCard();
    if (card == nullptr) {
        return false;
    }
    const bool read = sdmmc_read_sectors(card, destination, static_cast<size_t>(first_sector), count) == ESP_OK;
    ReleaseCard();
    return read;
}

bool SdCard::SectorLink::WriteSectors(uint64_t first_sector, size_t count, const uint8_t* source) {
    if (first_sector > std::numeric_limits<size_t>::max()) {
        return false;
    }
    sdmmc_card_t* card = AcquireCard();
    if (card == nullptr) {
        return false;
    }
    const bool written = sdmmc_write_sectors(card, source, static_cast<size_t>(first_sector), count) == ESP_OK;
    ReleaseCard();
    return written;
}

bool SdCard::SectorLink::Unbind(uint32_t timeout_ms) {
    card_.store(nullptr);
    const TickType_t started = xTaskGetTickCount();
    while (Busy()) {
        if (xTaskGetTickCount() - started >= pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(1U);
    }
    return true;
}

SdCard::~SdCard() { ReleaseSlot(); }

esp_err_t SdCard::ReleaseSlot() {
    if (slot_owned_) {
        // The IDF releases the controller when its last slot is deinitialized.
        const esp_err_t status = sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_0);
        if (status != ESP_OK) {
            ESP_LOGW(kTag, "SDMMC slot release failed: %s", esp_err_to_name(status));
            return status;
        }
        slot_owned_ = false;
    }
    return ESP_OK;
}

bool SdCard::Release() {
    if (!link_.Unbind(kDrainTimeoutMs)) {
        // The pointer is cleared, so no new transfer can start; the slot stays because
        // the card structure must outlive the transfer that is still using it. The caller
        // learns this: cutting the expansion rail now would be a powered card pull in
        // the middle of a write.
        ESP_LOGW(kTag, "card transactions did not drain; SDMMC slot kept");
        return false;
    }
    return ReleaseSlot() == ESP_OK;
}

std::expected<SdCard::Presence, esp_err_t> SdCard::Initialize() {
    if (link_.card() != nullptr) {
        return Presence::kBound;
    }
    // A transaction that outlived Release() still owns card_. sdmmc_card_init() zeroes the
    // whole object on entry, so identifying a new card now would pull the structure out
    // from under that transfer. The slot stays as it is and the next Dock announcement
    // (or the next wake) tries again.
    if (link_.Busy()) {
        ESP_LOGW(kTag, "a card transaction is still running; the socket is adopted on a later attempt");
        return std::unexpected(ESP_ERR_INVALID_STATE);
    }

    // Card detect is active low. It is also pin 10 of the left module slot, so a module
    // that drives that pin makes the reading meaningless; nothing is driven here.
    gpio_config_t detect{};
    detect.pin_bit_mask = BIT64(board::kCardDetect);
    detect.mode = GPIO_MODE_INPUT;
    detect.pull_up_en = GPIO_PULLUP_DISABLE;
    detect.pull_down_en = GPIO_PULLDOWN_DISABLE;
    const esp_err_t detect_status = gpio_config(&detect);
    if (detect_status != ESP_OK) {
        ESP_LOGW(kTag, "configure card detect input: %s", esp_err_to_name(detect_status));
        return std::unexpected(detect_status);
    }
    if (gpio_get_level(board::kCardDetect) != 0) {
        ESP_LOGI(kTag, "no card in the socket; Apps stay in the NOR app_store");
        return Presence::kEmpty;
    }

    // The card is identified at the default frequency: 20 MHz was validated on this
    // socket with a 4-bit bus.
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    sdmmc_host_state_t before{};
    const esp_err_t state_status = sdmmc_host_get_state(&before);
    if (state_status != ESP_OK) {
        ESP_LOGW(kTag, "query SDMMC host before initialization: %s", esp_err_to_name(state_status));
        return std::unexpected(state_status);
    }
    const esp_err_t host_status = sdmmc_host_init();
    if (host_status != ESP_OK) {
        ESP_LOGW(kTag, "SDMMC host unavailable: %s; Apps stay in the NOR app_store", esp_err_to_name(host_status));
        return std::unexpected(host_status);
    }
    // After a Dock was pulled off mid-transfer the slot may still be ours; the card is
    // identified again on the slot as it was configured.
    if (!slot_owned_) {
        sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
        slot.width = 4U;
        slot.clk = board::kCardClock;
        slot.cmd = board::kCardCommand;
        slot.d0 = board::kCardData0;
        slot.d1 = board::kCardData1;
        slot.d2 = board::kCardData2;
        slot.d3 = board::kCardData3;
        slot.cd = board::kCardDetect;
        slot.wp = SDMMC_SLOT_NO_WP;
        // The card only has weak external pull-ups on the data lines.
        slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
        const esp_err_t slot_status = sdmmc_host_init_slot(host.slot, &slot);
        if (slot_status != ESP_OK) {
            ESP_LOGW(kTag, "SDMMC slot unavailable: %s; Apps stay in the NOR app_store", esp_err_to_name(slot_status));
            // Legacy deinit() removes every slot. Use it only to undo our creation
            // of an empty controller. An already active controller belongs to its users.
            sdmmc_host_state_t after{};
            if (!before.host_initialized && sdmmc_host_get_state(&after) == ESP_OK && after.num_of_init_slots == 0) {
                const esp_err_t released = sdmmc_host_deinit();
                if (released != ESP_OK) {
                    ESP_LOGW(kTag, "empty SDMMC host release failed: %s", esp_err_to_name(released));
                }
            }
            return std::unexpected(slot_status);
        }
        slot_owned_ = true;
    }
    const esp_err_t card_status = sdmmc_card_init(&host, &card_);
    if (card_status != ESP_OK) {
        ESP_LOGW(kTag, "card not identified (%s); Apps stay in the NOR app_store", esp_err_to_name(card_status));
        ReleaseSlot();
        return std::unexpected(card_status);
    }
    if (card_.csd.capacity == 0U || card_.csd.sector_size == 0U || card_.csd.sector_size > kWorkspaceBytes) {
        ESP_LOGW(kTag, "SD card reports unsupported storage geometry");
        ReleaseSlot();
        return Presence::kRefused;
    }
    if (workspace_.size() == 0U && !workspace_.Allocate(kWorkspaceBytes)) {
        ESP_LOGW(kTag, "no PSRAM workspace for the card; Apps stay in the NOR app_store");
        ReleaseSlot();
        return std::unexpected(ESP_ERR_NO_MEM);
    }
    if (storage_.has_value()) {
        // The Host still holds the storage object it mounted at boot, with that medium's
        // geometry. A different card behind the same object would take writes meant for the
        // first one at the wrong offsets; an equal-sized one would not even show. So the
        // socket is only re-bound to the card it was mounted from (same CID). Anything else
        // stays unbound: the old mount then keeps answering "unavailable" until a reboot,
        // which is the honest answer for a Host that never unmounted it.
        if (mounted_cid_valid_ && !SameCard(card_.cid, mounted_cid_)) {
            ESP_LOGW(kTag, "a different card is in the socket (%s); the mounted card stays unavailable until reboot",
                     card_.cid.name);
            ReleaseSlot();
            return Presence::kRefused;
        }
        // The block interface retains the geometry published at boot. erase_size is the physical sector the storage
        // object was built with (program_size is deliberately 1 for the BundleFS commit marker, so comparing it with
        // the card's sector size would reject every re-seat of the same card).
        const uint64_t new_size = static_cast<uint64_t>(card_.csd.capacity) * card_.csd.sector_size;
        if (new_size != storage_->geometry().size_bytes ||
            static_cast<uint32_t>(card_.csd.sector_size) != storage_->geometry().erase_size ||
            static_cast<uint32_t>(card_.csd.sector_size) != mounted_sector_size_) {
            ESP_LOGW(kTag,
                     "the card's geometry changed since it was mounted; the mount stays unavailable until reboot");
            ReleaseSlot();
            return Presence::kRefused;
        }
    }
    if (!storage_.has_value()) {
        link_.Bind(&card_);
        storage_.emplace(link_, workspace_.View());
        mounted_cid_ = card_.cid;
        mounted_cid_valid_ = true;
        mounted_sector_size_ = static_cast<uint32_t>(card_.csd.sector_size);
    } else {
        link_.Bind(&card_);
    }
    const uint64_t size_bytes = storage_->geometry().size_bytes;
    ESP_LOGI(kTag, "ready: %s, %llu MiB, %u byte sectors", card_.cid.name,
             static_cast<unsigned long long>(size_bytes / kBytesPerMegabyte),
             static_cast<unsigned>(storage_->geometry().erase_size));
    return Presence::kBound;
}

}  // namespace micropixel::platform::candis
