// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <optional>

#include "device/contracts/block_storage.hpp"
#include "driver/sdmmc_host.h"
#include "esp_err.h"
#include "platform/memory/psram_buffer.hpp"
#include "platform/storage/sector_block_storage.hpp"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"

namespace micropixel::platform::reterminal_d1001 {

// microSD socket on SDMMC slot 0 (4-bit) as removable external App storage.
// Powered by GPIO46 (card rail switch) and the P4's on-chip LDO channel 4
// (SDMMC IO rail), with active-low card detect on GPIO45. When no card is
// present at boot, storage() stays null and Apps stay in the NOR app_store.
class SdCard final {
   public:
    SdCard() = default;
    SdCard(const SdCard&) = delete;
    SdCard& operator=(const SdCard&) = delete;
    ~SdCard();

    void Initialize();
    [[nodiscard]] device::BlockStorage* storage() {
        return storage_.has_value() ? &*storage_ : nullptr;  // NOLINT(readability-identifier-naming)
    }

   private:
    class SectorLink final : public storage::SectorDevice {
       public:
        void Bind(sdmmc_card_t* card) { card_ = card; }
        [[nodiscard]] uint32_t sector_size() const override;
        [[nodiscard]] uint64_t sector_count() const override;
        [[nodiscard]] bool ReadSectors(uint64_t first_sector, size_t count, uint8_t* destination) override;
        [[nodiscard]] bool WriteSectors(uint64_t first_sector, size_t count, const uint8_t* source) override;

       private:
        sdmmc_card_t* card_{};
    };

    void ReleaseResources();

    sdmmc_card_t card_{};
    sd_pwr_ctrl_handle_t power_{};
    bool slot_initialized_{};
    SectorLink link_{};
    memory::PsramBuffer<uint8_t> workspace_{};
    std::optional<storage::SectorBlockStorage> storage_{};
};

}  // namespace micropixel::platform::reterminal_d1001
