// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "driver/sdmmc_host.h"
#include "esp_err.h"
#include "platform/memory/psram_buffer.hpp"
#include "platform/storage/sector_block_storage.hpp"
#include "sdmmc_cmd.h"

namespace micropixel::platform::candis {

// microSD socket of the Dock as the board's external App storage medium. The card holds
// a BundleFS (never a filesystem): the App Store mounts it, downloaded Apps land there
// and the NOR app_store partition keeps Components and factory Apps.
//
// The medium is the user's, so the platform never formats it on its own: a foreign card
// shows up as "needs formatting" and the System settings ask first.
//
// The card shares the PMU's expansion switch with the Dock EEPROM, the IMU and the module
// slots. Whoever brings the card up owns that rail; this class only reads the card
// detect pin and drives the SDMMC slot.
//
// The socket sits on the Dock, so the card leaves with it: Release() takes the card down
// before the expansion domain loses power, and Initialize() adopts the card again when
// a Dock is mated. The storage object handed to the Host at boot stays alive either way;
// without a card its transactions simply fail.
class SdCard final {
   public:
    SdCard() = default;
    ~SdCard();
    SdCard(const SdCard&) = delete;
    SdCard& operator=(const SdCard&) = delete;

    enum class Presence { kBound, kEmpty, kRefused };
    // A driver error can be retried. A different medium must not serve the existing mount.
    [[nodiscard]] std::expected<Presence, esp_err_t> Initialize();
    // Stops the medium before its power goes away. The slot is released only once the
    // transactions already running have finished. Returns false when they did not finish
    // in time: the caller must then keep the expansion rail up, because the slot is still
    // live and a write may be in progress on the card.
    [[nodiscard]] bool Release();
    [[nodiscard]] device::BlockStorage* storage() {
        return storage_.has_value() ? &*storage_ : nullptr;  // NOLINT(readability-identifier-naming)
    }

   private:
    class SectorLink final : public storage::SectorDevice {
       public:
        void Bind(sdmmc_card_t* card) { card_.store(card, std::memory_order_release); }
        // Clears the card first, so no request starts after this point, then waits for
        // the ones already running. False means a transfer is still using the card.
        [[nodiscard]] bool Unbind(uint32_t timeout_ms);
        [[nodiscard]] sdmmc_card_t* card() const { return card_.load(std::memory_order_acquire); }
        // True while a transfer is still using the card object, including one that
        // outlived Unbind().
        [[nodiscard]] bool Busy() const { return in_flight_.load() != 0U; }
        [[nodiscard]] uint32_t sector_size() const override;
        [[nodiscard]] uint64_t sector_count() const override;
        [[nodiscard]] bool ReadSectors(uint64_t first_sector, size_t count, uint8_t* destination) override;
        [[nodiscard]] bool WriteSectors(uint64_t first_sector, size_t count, const uint8_t* source) override;

       private:
        [[nodiscard]] sdmmc_card_t* AcquireCard() const;
        void ReleaseCard() const { in_flight_.fetch_sub(1U); }
        std::atomic<sdmmc_card_t*> card_{};
        mutable std::atomic<uint32_t> in_flight_{};
    };

    // The card as the SDMMC host identified it. It is larger than a pointer, so it
    // stays out of the internal-RAM board object: SdCard lives with the board's other
    // PSRAM state.
    sdmmc_card_t card_{};
    esp_err_t ReleaseSlot();
    bool slot_owned_{};
    SectorLink link_{};
    // The card the Host mounted. A different one in the socket is never bound to the
    // storage object the Host still holds.
    sdmmc_cid_t mounted_cid_{};
    bool mounted_cid_valid_{};
    uint32_t mounted_sector_size_{};
    memory::PsramBuffer<uint8_t> workspace_{};
    std::optional<storage::SectorBlockStorage> storage_{};
};

}  // namespace micropixel::platform::candis
