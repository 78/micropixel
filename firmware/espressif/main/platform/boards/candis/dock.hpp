// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "platform/boards/candis/dock_descriptor.hpp"
#include "platform/boards/candis/pmic.hpp"

namespace micropixel::platform::candis {

// What is on the expansion connector, as the monitor last settled it.
enum class DockPresence : uint8_t {
    kAbsent,
    // A Dock answers at the descriptor address, but nobody has written its EEPROM.
    kUnprogrammed,
    kIdentified,
    // Something answers there with a damaged descriptor or one naming another board.
    kRejected,
};

// One module seat: whether a module EEPROM acknowledges the seat's address, and the
// descriptor it carries, if any. An ACK alone says nothing about the module.
struct DockModule final {
    bool responding{};
    bool descriptor_valid{};
    ExpansionIdentity identity{};
};

// Optional Candis Dock baseboard, watched while the firmware runs.
//
// The expansion switch stays on for the whole session, so the descriptor EEPROM of a
// Dock attached while the board runs is powered as soon as the connectors meet and
// can be read at once. Nothing else announces a Dock: it is present while its
// descriptor address acknowledges on the expansion bus. The monitor probes that
// address, settles the answer against the contact bounce of a connector being mated,
// reads the descriptor whenever a Dock appears and reports the change to the board,
// which brings the Dock's devices up or down. The module seats are watched the same
// way while a Dock is present.
//
// Threads: Start() and Stop() run on the board's task; the probes and the callbacks
// on the monitor task, except the callback for a Dock already attached at Start().
// The accessors may be called from any task.
class Dock final {
   public:
    static constexpr size_t kSeats = 2U;

    using DockChanged = void (*)(void* context, DockPresence presence, const DockIdentity& identity);
    using ModuleChanged = void (*)(void* context, uint8_t address, bool present);
    // Called on every poll round while a Dock answers, so the board can retry a device
    // whose bring-up failed earlier in this connection (an IMU that NACKed on the first
    // rail ramp, a card slot that was busy). Optional.
    using DockStillPresent = void (*)(void* context);

    struct Callbacks final {
        DockChanged dock_changed{};
        ModuleChanged module_changed{};
        DockStillPresent dock_still_present{};
        void* context{};
    };

    explicit Dock(PowerController& power) : power_(power) {}
    Dock(const Dock&) = delete;
    Dock& operator=(const Dock&) = delete;
    ~Dock();

    // Raises the expansion switch and leaves it on, opens the expansion bus and answers
    // once synchronously, so that a Dock attached at boot is reported before this
    // returns. Without one the switch and the bus stay up for a Dock attached later.
    //
    // With `probe_first` false the monitor's first round gives that answer on its own
    // task instead, and Start() returns as soon as the monitor exists: a wake lets the
    // Dock's devices come up while the panel does. WaitForFirstRound() then stands in for
    // the answer Start() would have given, once the board is ready for it.
    [[nodiscard]] esp_err_t Start(Callbacks callbacks, bool probe_first = true);
    // Returns once the monitor has finished its first round after a Start() that did not
    // probe, so that a Dock on the connector has been reported and its devices brought up,
    // or the connector has been found empty. True at once when there was nothing to wait
    // for. Runs on the board's task.
    [[nodiscard]] bool WaitForFirstRound(TickType_t timeout);
    // Stops the monitor task and leaves the bus and the expansion switch up. Callers that
    // must drain in-flight card traffic before the rail goes away (a sleep cycle) use
    // this first, take the devices down, then call Stop().
    void StopMonitoring();
    // Stops watching and releases the bus and the switch. The board takes the Dock's
    // devices down before calling this; nothing is announced any more.
    [[nodiscard]] esp_err_t Stop();

    [[nodiscard]] DockPresence presence() const { return presence_.load(std::memory_order_acquire); }
    // Whether the connector is known to be empty, as opposed to not identified yet: a
    // caller that waits for a Dock stops at this, and keeps waiting through a round whose
    // probe did not finish or whose descriptor did not read.
    [[nodiscard]] bool ConnectorConfirmedEmpty() const {
        return empty_rounds_.load(std::memory_order_acquire) >= kEmptyAnswers;
    }
    // A copy of the last descriptor read, filled in only while a Dock is identified.
    [[nodiscard]] DockIdentity identity() const;
    // Why the last descriptor read did not identify a Dock; kIdentified once one did.
    [[nodiscard]] DockProbe probe() const;
    // An ACK only says that the reserved seat address responds, not what is seated there.
    [[nodiscard]] DockModule left_module() const { return Module(0U); }
    [[nodiscard]] DockModule right_module() const { return Module(1U); }

    [[nodiscard]] static const char* Describe(DockPresence presence);

   private:
    using Image = std::array<uint8_t, dock_descriptor::kBytes>;

    // kSilent is a bus at rest that nobody answered on; kFault is the bus or the
    // controller itself failing, which says nothing about what is attached.
    enum class Answer : uint8_t { kAck, kSilent, kFault };

    struct Seat final {
        std::atomic<bool> responding{};
        // Monitor task only, between a seat's two announcements.
        bool descriptor_valid{};
        ExpansionIdentity identity{};
    };

    static void MonitorEntry(void* context);
    void MonitorLoop();
    // One probe round: the Dock first, then the seats while a Dock is present. Returns the
    // descriptor answer; `completed` tells the monitor whether the bus finished the probe at
    // all, which is what the backoff is keyed on.
    Answer Poll(bool* completed);
    void Attach();
    void Detach();
    void PollSeat(size_t seat);
    void AnnounceSeat(size_t seat, bool present);
    // `completed` is false when the transfer never finished (a timeout or a controller
    // error), so the monitor can back off instead of logging one driver error per attempt.
    [[nodiscard]] Answer Probe(uint8_t address, bool* completed = nullptr) const;
    // `count` answers in a row, `kSettleDelay` apart, equal to the one just seen.
    [[nodiscard]] bool Confirm(uint8_t address, Answer answer, uint32_t count) const;
    [[nodiscard]] esp_err_t ReadDescriptor(uint8_t address, Image& image);
    [[nodiscard]] esp_err_t RemoveDescriptor();
    // Restarts the controller and clocks a slave that still holds SDA low.
    void RecoverBus() const;
    [[nodiscard]] static DockPresence Classify(const Image& image, DockIdentity& identity, DockProbe& probe);
    void SetPresence(DockPresence presence, const DockIdentity& identity, DockProbe probe);
    [[nodiscard]] DockModule Module(size_t seat) const;

    PowerController& power_;
    Callbacks callbacks_{};
    i2c_master_bus_handle_t bus_{};
    i2c_master_dev_handle_t descriptor_{};
    TaskHandle_t monitor_{};
    StaticSemaphore_t stopped_storage_{};
    SemaphoreHandle_t stopped_{};
    // Given by the monitor after the round that stands in for Start()'s own probe.
    StaticSemaphore_t first_round_storage_{};
    SemaphoreHandle_t first_round_{};
    std::atomic<bool> first_round_pending_{false};
    std::atomic<DockPresence> presence_{DockPresence::kAbsent};
    // Monitor task: completed rounds in a row in which nobody answered at the descriptor
    // address. A round that did not finish, or that was answered, resets the count: a bus
    // that fails says nothing about what is on the connector.
    std::atomic<uint8_t> empty_rounds_{0U};
    static constexpr uint8_t kEmptyAnswers = 2U;
    // Guarded by state_lock_: written by the monitor, copied for the accessors.
    mutable portMUX_TYPE state_lock_ = portMUX_INITIALIZER_UNLOCKED;
    DockIdentity identity_{};
    DockProbe probe_{DockProbe::kIdentified};
    std::array<Seat, kSeats> seats_{};
    // Monitor task only: a bus that stays in fault is logged once, as is its recovery.
    mutable bool bus_in_fault_{};
    bool expansion_raised_{};
};

}  // namespace micropixel::platform::candis
