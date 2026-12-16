// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/reterminal-d1001/sd_card.hpp"

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/boards/reterminal-d1001/board_config.hpp"
#include "sdmmc_cmd.h"

namespace micropixel::platform::reterminal_d1001 {
namespace {

constexpr char kTag[] = "d1001_sdcard";
constexpr size_t kWorkspaceBytes = 32U * 1024U;
constexpr uint32_t kBytesPerMegabyte = 1024U * 1024U;

void ApplyBusDriveStrength() {
    // Matches Seeed's reTerminal D1001 BSP to limit SDMMC signal overshoot.
    (void)gpio_set_drive_capability(board::kSdCardClock, GPIO_DRIVE_CAP_1);
    (void)gpio_set_drive_capability(board::kSdCardCommand, GPIO_DRIVE_CAP_1);
    (void)gpio_set_drive_capability(board::kSdCardData0, GPIO_DRIVE_CAP_1);
    (void)gpio_set_drive_capability(board::kSdCardData1, GPIO_DRIVE_CAP_1);
    (void)gpio_set_drive_capability(board::kSdCardData2, GPIO_DRIVE_CAP_1);
    (void)gpio_set_drive_capability(board::kSdCardData3, GPIO_DRIVE_CAP_1);
}

}  // namespace

SdCard::~SdCard() { ReleaseResources(); }

void SdCard::ReleaseResources() {
    if (slot_initialized_) {
        (void)sdmmc_host_deinit_slot(SDMMC_HOST_SLOT_0);
        slot_initialized_ = false;
    }
    if (power_ != nullptr) {
        (void)sd_pwr_ctrl_del_on_chip_ldo(power_);
        power_ = nullptr;
    }
    (void)gpio_set_level(board::kSdCardPowerEnable, 0);
}

uint32_t SdCard::SectorLink::sector_size() const {
    return card_ != nullptr ? static_cast<uint32_t>(card_->csd.sector_size) : 0U;
}

uint64_t SdCard::SectorLink::sector_count() const {
    return card_ != nullptr ? static_cast<uint64_t>(card_->csd.capacity) : 0U;
}

bool SdCard::SectorLink::ReadSectors(uint64_t first_sector, size_t count, uint8_t* destination) {
    return card_ != nullptr &&
           sdmmc_read_sectors(card_, destination, static_cast<size_t>(first_sector), count) == ESP_OK;
}

bool SdCard::SectorLink::WriteSectors(uint64_t first_sector, size_t count, const uint8_t* source) {
    return card_ != nullptr && sdmmc_write_sectors(card_, source, static_cast<size_t>(first_sector), count) == ESP_OK;
}

void SdCard::Initialize() {
    gpio_config_t pwr_cfg{};
    pwr_cfg.pin_bit_mask = 1ULL << board::kSdCardPowerEnable;
    pwr_cfg.mode = GPIO_MODE_OUTPUT;
    pwr_cfg.pull_up_en = GPIO_PULLUP_DISABLE;
    pwr_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    pwr_cfg.intr_type = GPIO_INTR_DISABLE;
    if (const esp_err_t status = gpio_config(&pwr_cfg); status != ESP_OK) {
        ESP_LOGW(kTag, "configure SD power pin failed: %s; Apps stay in the NOR app_store", esp_err_to_name(status));
        return;
    }

    // Power-cycle the card rail before probing card detect so any pull-up tied
    // to the card rail settles and a soft-rebooted card resets cleanly.
    (void)gpio_set_level(board::kSdCardPowerEnable, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    (void)gpio_set_level(board::kSdCardPowerEnable, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    gpio_config_t detect_cfg{};
    detect_cfg.pin_bit_mask = 1ULL << board::kSdCardDetect;
    detect_cfg.mode = GPIO_MODE_INPUT;
    detect_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    detect_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    detect_cfg.intr_type = GPIO_INTR_DISABLE;
    if (const esp_err_t status = gpio_config(&detect_cfg); status != ESP_OK) {
        ESP_LOGW(kTag, "configure SD detect pin failed: %s; Apps stay in the NOR app_store", esp_err_to_name(status));
        ReleaseResources();
        return;
    }

    // Active-low mechanical card detect switch.
    if (gpio_get_level(board::kSdCardDetect) != 0) {
        ESP_LOGI(kTag, "no card in the socket; Apps stay in the NOR app_store");
        ReleaseResources();
        return;
    }

    sd_pwr_ctrl_ldo_config_t ldo_config{};
    ldo_config.ldo_chan_id = board::kSdCardLdoChannel;
    const esp_err_t power_status = sd_pwr_ctrl_new_on_chip_ldo(&ldo_config, &power_);
    if (power_status != ESP_OK) {
        power_ = nullptr;
        ESP_LOGW(kTag, "card IO rail unavailable: %s; Apps stay in the NOR app_store", esp_err_to_name(power_status));
        ReleaseResources();
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
    host.pwr_ctrl_handle = power_;
    const esp_err_t host_status = sdmmc_host_init();
    if (host_status != ESP_OK) {
        ESP_LOGW(kTag, "SDMMC host unavailable: %s; Apps stay in the NOR app_store", esp_err_to_name(host_status));
        ReleaseResources();
        return;
    }

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = board::kSdCardBusWidth;
    slot.clk = board::kSdCardClock;
    slot.cmd = board::kSdCardCommand;
    slot.d0 = board::kSdCardData0;
    slot.d1 = board::kSdCardData1;
    slot.d2 = board::kSdCardData2;
    slot.d3 = board::kSdCardData3;
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    const esp_err_t slot_status = sdmmc_host_init_slot(host.slot, &slot);
    if (slot_status != ESP_OK) {
        ESP_LOGW(kTag, "SDMMC slot unavailable: %s; Apps stay in the NOR app_store", esp_err_to_name(slot_status));
        ReleaseResources();
        return;
    }
    slot_initialized_ = true;
    ApplyBusDriveStrength();

    esp_err_t card_status = sdmmc_card_init(&host, &card_);
    if (card_status != ESP_OK) {
        ESP_LOGW(kTag, "SD high-speed init failed (%s); retrying at 20 MHz", esp_err_to_name(card_status));
        host.max_freq_khz = SDMMC_FREQ_DEFAULT;
        card_status = sdmmc_card_init(&host, &card_);
    }
    if (card_status != ESP_OK) {
        ESP_LOGW(kTag, "card not identified (%s); Apps stay in the NOR app_store", esp_err_to_name(card_status));
        ReleaseResources();
        return;
    }

    if (card_.csd.capacity == 0U || card_.csd.sector_size == 0U || card_.csd.sector_size > kWorkspaceBytes) {
        ESP_LOGW(kTag, "SD card reports unsupported storage geometry; Apps stay in the NOR app_store");
        ReleaseResources();
        return;
    }
    if (!workspace_.Allocate(kWorkspaceBytes)) {
        ESP_LOGW(kTag, "no PSRAM workspace for the card; Apps stay in the NOR app_store");
        ReleaseResources();
        return;
    }

    link_.Bind(&card_);
    storage_.emplace(link_, workspace_.View());
    const uint64_t size_bytes = storage_->geometry().size_bytes;
    ESP_LOGI(kTag, "ready: %s, %llu MiB, %u byte sectors", card_.cid.name,
             static_cast<unsigned long long>(size_bytes / kBytesPerMegabyte),
             static_cast<unsigned>(storage_->geometry().erase_size));
}

}  // namespace micropixel::platform::reterminal_d1001
