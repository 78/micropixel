// SPDX-License-Identifier: Apache-2.0
#include "platform/boards/candis/dock.hpp"

#include <array>
#include <cinttypes>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "platform/boards/candis/board_config.hpp"
#include "platform/buses/i2c_executor.hpp"
#include "work/task_policy.hpp"

namespace micropixel::platform::candis {
namespace {

constexpr char kTag[] = "candis_dock";
constexpr uint32_t kProbeTimeoutMs = 30U;
constexpr uint32_t kReadTimeoutMs = 40U;
constexpr uint32_t kBusSpeedHz = 100000U;
// A Dock appears or disappears between two polls. Contact bounce is settled by asking
// again a moment later instead of by waiting longer.
constexpr TickType_t kIdlePeriod = pdMS_TO_TICKS(250);
// A bus that cannot even complete a probe is not the same as one that answers "absent":
// without the connector's pull-ups every transfer times out, and the driver logs an error
// each time. Repeated faults back the monitor off instead of hammering the bus.
constexpr TickType_t kFaultPeriod = pdMS_TO_TICKS(2000);
constexpr uint32_t kFaultsBeforeBackoff = 3U;
constexpr TickType_t kPresentPeriod = pdMS_TO_TICKS(500);
constexpr TickType_t kSettleDelay = pdMS_TO_TICKS(30);
constexpr uint32_t kAttachAnswers = 2U;
constexpr uint32_t kDetachAnswers = 3U;
// Descriptor reads and probes are short; the stack covers the deepest log line.
constexpr uint32_t kMonitorStackBytes = 4096U;
constexpr UBaseType_t kMonitorPriority = task_policy::kRemoteControlPriority;

constexpr uint8_t kSeatAddresses[Dock::kSeats] = {board::kDockLeftModuleAddress, board::kDockRightModuleAddress};
constexpr const char* kSeatNames[Dock::kSeats] = {"left", "right"};
static_assert(Dock::kSeats == sizeof(kSeatAddresses) / sizeof(kSeatAddresses[0]));
static_assert(Dock::kSeats == sizeof(kSeatNames) / sizeof(kSeatNames[0]));

// Executor-side work: one raw read of the PMU output enable register. The state rides on
// the caller's stack; the executor only borrows it for the duration of the operation.
struct OutputRead final {
    PowerController* power{};
    uint8_t outputs{};
};

esp_err_t ReadOutputs(void* argument) {
    auto& read = *static_cast<OutputRead*>(argument);
    return read.power->pmic().chip().ReadRegister(0x90U, read.outputs);
}

}  // namespace

Dock::~Dock() { (void)Stop(); }

esp_err_t Dock::Start(Callbacks callbacks, bool probe_first) {
    if (monitor_ != nullptr) {
        return ESP_OK;
    }
    first_round_pending_.store(false, std::memory_order_release);
    if (bus_ == nullptr) {
        // The Dock bus is routed on the UART0 pads.
        if (uart_is_driver_installed(UART_NUM_0)) {
            ESP_LOGE(kTag, "UART0 owns GPIO%d/GPIO%d; the Dock bus cannot be opened", board::kDockI2cClock,
                     board::kDockI2cData);
            return ESP_ERR_INVALID_STATE;
        }
        const esp_err_t power_status = power_.EnableRail(Rail::kExpansion);
        if (power_status != ESP_OK) {
            ESP_LOGE(kTag, "expansion power unavailable: %s", esp_err_to_name(power_status));
            OutputRead read{.power = &power_};
            if (power_.pmic().Invoke(buses::I2cExecutor::Priority::kNormal, ReadOutputs, &read) == ESP_OK) {
                // The rule this board keeps is not to switch the expansion on while ALDO3
                // is on: bit 2 of REG90 then explains the refusal.
                const uint8_t outputs = read.outputs;
                ESP_LOGE(kTag, "PMU outputs at that moment: 0x%02x (ALDO3 %s, DC1SW %s)", outputs,
                         (outputs & 0x04U) != 0U ? "on" : "off", (outputs & 0x80U) != 0U ? "on" : "off");
            }
            return power_status;
        }
        expansion_raised_ = true;

        // The slot side of the level shifter has no pull-up on this side of the connector.
        i2c_master_bus_config_t config{};
        config.i2c_port = board::kDockI2c;
        config.sda_io_num = board::kDockI2cData;
        config.scl_io_num = board::kDockI2cClock;
        config.clk_source = I2C_CLK_SRC_DEFAULT;
        config.glitch_ignore_cnt = 7U;
        config.flags.enable_internal_pullup = true;
        const esp_err_t bus_status = i2c_new_master_bus(&config, &bus_);
        if (bus_status != ESP_OK) {
            ESP_LOGE(kTag, "Dock I2C bus unavailable: %s", esp_err_to_name(bus_status));
            const esp_err_t cleanup = Stop();
            return cleanup == ESP_OK ? bus_status : cleanup;
        }

        // A module that is seated on a slot the switch does not power can hold a line
        // low. The lines are read once, at rest, before anything is transmitted.
        const int clock_level = gpio_get_level(board::kDockI2cClock);
        const int data_level = gpio_get_level(board::kDockI2cData);
        if (clock_level == 0 || data_level == 0) {
            ESP_LOGE(kTag,
                     "expansion bus held low: a module on the left or right slot may be unpowered and clamping it");
        }
    }

    callbacks_ = callbacks;
    empty_rounds_.store(0U, std::memory_order_release);
    // Answer once synchronously, so that a Dock already on the connector is reported
    // before the board finishes starting. A caller that restores its screen first leaves
    // the answer to the monitor's first round.
    if (probe_first) {
        switch (Probe(board::kDockDescriptorAddress)) {
            case Answer::kAck:
                Attach();
                break;
            case Answer::kSilent:
                ESP_LOGI(kTag, "no Dock on the expansion connector; watching 0x%02x", board::kDockDescriptorAddress);
                break;
            case Answer::kFault:
                ESP_LOGW(kTag, "expansion bus not usable yet; watching 0x%02x", board::kDockDescriptorAddress);
                break;
        }
    } else {
        first_round_pending_.store(true, std::memory_order_release);
    }

    stopped_ = xSemaphoreCreateBinaryStatic(&stopped_storage_);
    ESP_RETURN_ON_FALSE(stopped_ != nullptr, ESP_ERR_NO_MEM, kTag, "create Dock monitor semaphore");
    first_round_ = xSemaphoreCreateBinaryStatic(&first_round_storage_);
    if (first_round_ == nullptr) {
        vSemaphoreDelete(stopped_);
        stopped_ = nullptr;
        first_round_pending_.store(false, std::memory_order_release);
        ESP_LOGE(kTag, "Dock first-round semaphore could not be created");
        return ESP_ERR_NO_MEM;
    }
    const BaseType_t created = xTaskCreatePinnedToCore(MonitorEntry, "candis_dock", kMonitorStackBytes, this,
                                                       kMonitorPriority, &monitor_, task_policy::kSystemCore);
    if (created != pdPASS) {
        vSemaphoreDelete(stopped_);
        stopped_ = nullptr;
        vSemaphoreDelete(first_round_);
        first_round_ = nullptr;
        first_round_pending_.store(false, std::memory_order_release);
        ESP_LOGE(kTag, "Dock monitor could not be created");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool Dock::WaitForFirstRound(TickType_t timeout) {
    if (!first_round_pending_.load(std::memory_order_acquire)) {
        return true;
    }
    return first_round_ != nullptr && xSemaphoreTake(first_round_, timeout) == pdTRUE;
}

void Dock::StopMonitoring() {
    if (monitor_ != nullptr) {
        xTaskNotifyGive(monitor_);
        (void)xSemaphoreTake(stopped_, portMAX_DELAY);
        monitor_ = nullptr;
    }
    if (stopped_ != nullptr) {
        vSemaphoreDelete(stopped_);
        stopped_ = nullptr;
    }
    if (first_round_ != nullptr) {
        vSemaphoreDelete(first_round_);
        first_round_ = nullptr;
    }
    first_round_pending_.store(false, std::memory_order_release);
    empty_rounds_.store(0U, std::memory_order_release);
}

esp_err_t Dock::Stop() {
    StopMonitoring();
    ESP_RETURN_ON_ERROR(RemoveDescriptor(), kTag, "detach Dock EEPROM");
    if (bus_ != nullptr) {
        ESP_RETURN_ON_ERROR(i2c_del_master_bus(bus_), kTag, "release Dock I2C bus");
        bus_ = nullptr;
    }
    // i2c_del_master_bus() clears the output/OD configuration but leaves the internal
    // pull-ups enabled. With the Dock unpowered across a sleep, a clamped SDA/SCL then
    // leaks through the pull-up, so the two lines are released explicitly.
    if (expansion_raised_) {
        for (gpio_num_t line : {board::kDockI2cData, board::kDockI2cClock}) {
            ESP_RETURN_ON_ERROR(gpio_pullup_dis(line), kTag, "release Dock I2C pull-up");
        }
        ESP_RETURN_ON_ERROR(power_.DisableRail(Rail::kExpansion), kTag, "switch off Dock power");
        expansion_raised_ = false;
    }
    for (Seat& seat : seats_) {
        seat.responding.store(false, std::memory_order_release);
    }
    SetPresence(DockPresence::kAbsent, DockIdentity{}, DockProbe::kNoResponse);
    return ESP_OK;
}

DockIdentity Dock::identity() const {
    portENTER_CRITICAL(&state_lock_);
    const DockIdentity identity = identity_;
    portEXIT_CRITICAL(&state_lock_);
    return identity;
}

DockProbe Dock::probe() const {
    portENTER_CRITICAL(&state_lock_);
    const DockProbe probe = probe_;
    portEXIT_CRITICAL(&state_lock_);
    return probe;
}

const char* Dock::Describe(DockPresence presence) {
    switch (presence) {
        case DockPresence::kAbsent:
            return "absent";
        case DockPresence::kUnprogrammed:
            return "unprogrammed";
        case DockPresence::kIdentified:
            return "identified";
        case DockPresence::kRejected:
            return "rejected";
    }
    return "unknown";
}

void Dock::MonitorEntry(void* context) { static_cast<Dock*>(context)->MonitorLoop(); }

void Dock::MonitorLoop() {
    uint32_t faults = 0U;
    const auto next_period = [&faults, this]() {
        if (presence_.load(std::memory_order_acquire) != DockPresence::kAbsent) {
            return kPresentPeriod;
        }
        return faults >= kFaultsBeforeBackoff ? kFaultPeriod : kIdlePeriod;
    };
    // After a Start() that left its probe to the monitor, the first round runs at once;
    // otherwise Start() already answered for the moment it ran, and the first round waits
    // a period, so Stop() reaches the task even when the connector stays quiet.
    TickType_t period =
        first_round_pending_.load(std::memory_order_acquire) ? 0U : static_cast<TickType_t>(next_period());
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, period) != 0U) {
            break;
        }
        bool completed = false;
        (void)Poll(&completed);
        if (first_round_pending_.exchange(false, std::memory_order_acq_rel)) {
            (void)xSemaphoreGive(first_round_);
        }
        // A bus that cannot finish a probe is not a connector answer: without the Dock's
        // pull-ups every attempt times out and the driver logs one error per attempt, so the
        // monitor backs off instead of hammering the bus every kIdlePeriod.
        faults = completed ? 0U : faults + 1U;
        period = next_period();
    }
    (void)xSemaphoreGive(stopped_);
    vTaskDelete(nullptr);
}

Dock::Answer Dock::Poll(bool* completed) {
    const bool attached = presence_.load(std::memory_order_acquire) != DockPresence::kAbsent;
    const Answer answer = Probe(board::kDockDescriptorAddress, completed);
    // A probe that finished and was not answered counts towards an empty connector. One
    // that was answered does not, and one that did not finish says nothing.
    if (answer == Answer::kSilent && completed != nullptr && *completed) {
        const uint8_t rounds = static_cast<uint8_t>(empty_rounds_.load(std::memory_order_acquire) + 1U);
        empty_rounds_.store(std::min(rounds, kEmptyAnswers), std::memory_order_release);
    } else {
        empty_rounds_.store(0U, std::memory_order_release);
    }
    if (answer == Answer::kFault) {
        // The bus, not the connector, failed: it says nothing about what is attached.
        return answer;
    }
    if (!attached) {
        if (answer == Answer::kAck && Confirm(board::kDockDescriptorAddress, Answer::kAck, kAttachAnswers)) {
            Attach();
        }
        return answer;
    }
    if (answer == Answer::kAck) {
        if (presence() == DockPresence::kRejected) {
            return answer;
        }
        for (size_t seat = 0U; seat < kSeats; ++seat) {
            PollSeat(seat);
        }
        if (callbacks_.dock_still_present != nullptr) {
            callbacks_.dock_still_present(callbacks_.context);
        }
        return answer;
    }
    // A Dock that is pulled off NACKs at once; one whose contacts are still scraping may
    // answer every other probe.
    if (Confirm(board::kDockDescriptorAddress, Answer::kSilent, kDetachAnswers)) {
        Detach();
    }
    return answer;
}

void Dock::Attach() {
    // Nothing has been bound yet, so a descriptor that cannot be read right now leaves
    // the state alone and the next round probes again.
    Image image{};
    const esp_err_t status = ReadDescriptor(board::kDockDescriptorAddress, image);
    if (status != ESP_OK) {
        ESP_LOGD(kTag, "descriptor read failed: %s", esp_err_to_name(status));
        if (status == ESP_ERR_TIMEOUT) {
            RecoverBus();
        }
        return;
    }
    DockIdentity identity{};
    DockProbe probe = DockProbe::kIdentified;
    const DockPresence presence = Classify(image, identity, probe);
    SetPresence(presence, identity, probe);
    switch (presence) {
        case DockPresence::kIdentified:
            ESP_LOGI(kTag, "Dock attached: name=%s revision=%u.%u serial=%" PRIu32, identity.name.data(),
                     identity.hardware_revision >> 8U, identity.hardware_revision & 0xffU, identity.serial_number);
            break;
        case DockPresence::kUnprogrammed:
            // The devices are the same on every Dock; only the identity is missing.
            ESP_LOGW(kTag,
                     "Dock attached at 0x%02x with a blank descriptor: devices are brought up, the identity waits "
                     "for a programmed EEPROM",
                     board::kDockDescriptorAddress);
            break;
        case DockPresence::kRejected:
            ESP_LOGW(kTag, "Dock at 0x%02x rejected: %s", board::kDockDescriptorAddress, candis::Describe(probe));
            break;
        case DockPresence::kAbsent:
            break;
    }
    if (callbacks_.dock_changed != nullptr) {
        callbacks_.dock_changed(callbacks_.context, presence, identity);
    }
    if (presence == DockPresence::kRejected) {
        return;
    }
    // Report a module that is already seated with the Dock's arrival, not a period later.
    for (size_t seat = 0; seat < kSeats; ++seat) {
        PollSeat(seat);
    }
}

void Dock::Detach() {
    ESP_LOGW(kTag, "Dock removed from the expansion connector");
    for (size_t seat = 0; seat < kSeats; ++seat) {
        AnnounceSeat(seat, false);
    }
    const DockIdentity empty{};
    SetPresence(DockPresence::kAbsent, empty, DockProbe::kNoResponse);
    if (callbacks_.dock_changed != nullptr) {
        callbacks_.dock_changed(callbacks_.context, DockPresence::kAbsent, empty);
    }
}

void Dock::PollSeat(size_t seat) {
    const uint8_t address = kSeatAddresses[seat];
    Seat& state = seats_[seat];
    const bool there = state.responding.load(std::memory_order_acquire);
    const Answer answer = Probe(address);
    if (answer == Answer::kFault) {
        return;
    }
    if (!there) {
        if (answer != Answer::kAck || !Confirm(address, Answer::kAck, kAttachAnswers)) {
            return;
        }
        Image image{};
        ExpansionIdentity identity{};
        bool descriptor_valid = false;
        const esp_err_t status = ReadDescriptor(address, image);
        if (status == ESP_OK) {
            const std::expected<ExpansionIdentity, DockProbe> decoded =
                DecodeExpansionDescriptor(image.data(), image.size());
            if (decoded.has_value()) {
                identity = *decoded;
                descriptor_valid = true;
            } else {
                ESP_LOGW(kTag, "%s seat at 0x%02x: descriptor rejected: %s", kSeatNames[seat], address,
                         candis::Describe(decoded.error()));
            }
        } else {
            ESP_LOGW(kTag, "%s seat at 0x%02x: descriptor unreadable: %s", kSeatNames[seat], address,
                     esp_err_to_name(status));
        }
        portENTER_CRITICAL(&state_lock_);
        state.descriptor_valid = descriptor_valid;
        state.identity = identity;
        portEXIT_CRITICAL(&state_lock_);
        // The seat answers; the descriptor only says what is seated there.
        AnnounceSeat(seat, true);
        return;
    }
    if (answer == Answer::kAck) {
        return;
    }
    if (Confirm(address, Answer::kSilent, kDetachAnswers)) {
        AnnounceSeat(seat, false);
    }
}

void Dock::AnnounceSeat(size_t seat, bool present) {
    if (seats_[seat].responding.load(std::memory_order_acquire) == present) {
        return;
    }
    seats_[seat].responding.store(present, std::memory_order_release);
    const uint8_t address = kSeatAddresses[seat];
    if (present) {
        ExpansionIdentity identity{};
        bool descriptor_valid = false;
        portENTER_CRITICAL(&state_lock_);
        descriptor_valid = seats_[seat].descriptor_valid;
        identity = seats_[seat].identity;
        portEXIT_CRITICAL(&state_lock_);
        if (descriptor_valid) {
            ESP_LOGI(kTag, "%s module at 0x%02x: name=%s board=0x%02x product=0x%04x revision=%u.%u serial=%" PRIu32,
                     kSeatNames[seat], address, identity.name.data(), identity.board_type, identity.product,
                     identity.hardware_revision >> 8U, identity.hardware_revision & 0xffU, identity.serial_number);
        } else {
            ESP_LOGW(kTag, "%s module at 0x%02x: seated without a usable descriptor", kSeatNames[seat], address);
        }
    } else {
        ESP_LOGW(kTag, "%s module at 0x%02x removed", kSeatNames[seat], address);
    }
    if (callbacks_.module_changed != nullptr) {
        callbacks_.module_changed(callbacks_.context, address, present);
    }
}

Dock::Answer Dock::Probe(uint8_t address, bool* completed) const {
    if (bus_ == nullptr) {
        if (completed != nullptr) {
            *completed = false;
        }
        return Answer::kFault;
    }
    const esp_err_t status = i2c_master_probe(bus_, address, kProbeTimeoutMs);
    // Only a transfer that finished says something about the connector. A timeout means the
    // bus itself is not working (the connector is unpowered and has no pull-ups), which the
    // monitor must not confuse with a fast NACK from an empty seat.
    if (completed != nullptr) {
        *completed = status == ESP_OK || status == ESP_ERR_NOT_FOUND || status == ESP_ERR_INVALID_RESPONSE;
    }
    if (status == ESP_OK) {
        return Answer::kAck;
    }
    if (status == ESP_ERR_NOT_FOUND || status == ESP_ERR_INVALID_RESPONSE) {
        return Answer::kSilent;
    }
    // The transaction did not complete: the rail may still be rising, or a slave stranded
    // in the middle of a byte may be holding SDA. Nothing can be concluded from it, so it
    // is a fault and never a "seat is empty" answer: mapping a timeout to kSilent let three
    // timeouts in a row "confirm" a removal and tore down the card and IMU of a Dock that
    // was still attached.
    RecoverBus();
    return Answer::kFault;
}

bool Dock::Confirm(uint8_t address, Answer answer, uint32_t count) const {
    for (uint32_t index = 1U; index < count; ++index) {
        vTaskDelay(kSettleDelay);
        if (Probe(address) != answer) {
            return false;
        }
    }
    return true;
}

esp_err_t Dock::RemoveDescriptor() {
    if (descriptor_ != nullptr) {
        const esp_err_t status = i2c_master_bus_rm_device(descriptor_);
        if (status != ESP_OK) {
            return status;
        }
        descriptor_ = nullptr;
    }
    return ESP_OK;
}

esp_err_t Dock::ReadDescriptor(uint8_t address, Image& image) {
    if (bus_ == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    i2c_device_config_t config{};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = address;
    config.scl_speed_hz = kBusSpeedHz;
    ESP_RETURN_ON_ERROR(RemoveDescriptor(), kTag, "release previous Dock EEPROM");
    esp_err_t status = i2c_master_bus_add_device(bus_, &config, &descriptor_);
    if (status != ESP_OK) {
        return status;
    }
    const uint8_t offset = 0U;
    status =
        i2c_master_transmit_receive(descriptor_, &offset, sizeof(offset), image.data(), image.size(), kReadTimeoutMs);
    const esp_err_t removed = RemoveDescriptor();
    return status == ESP_OK ? removed : status;
}

void Dock::RecoverBus() const {
    if (bus_ == nullptr) {
        return;
    }
    const esp_err_t status = i2c_master_bus_reset(bus_);
    if (status == ESP_OK) {
        if (bus_in_fault_) {
            ESP_LOGW(kTag, "expansion bus recovered");
            bus_in_fault_ = false;
        }
        return;
    }
    if (!bus_in_fault_) {
        ESP_LOGE(kTag, "expansion bus will not reset: %s", esp_err_to_name(status));
        bus_in_fault_ = true;
    }
}

DockPresence Dock::Classify(const Image& image, DockIdentity& identity, DockProbe& probe) {
    if (dock_descriptor::IsBlankImage(image.data(), image.size())) {
        probe = DockProbe::kInvalidResponse;
        return DockPresence::kUnprogrammed;
    }
    const std::expected<DockIdentity, DockProbe> decoded = DecodeDockDescriptor(image.data(), image.size());
    if (!decoded.has_value()) {
        probe = decoded.error();
        return DockPresence::kRejected;
    }
    identity = *decoded;
    probe = DockProbe::kIdentified;
    return DockPresence::kIdentified;
}

void Dock::SetPresence(DockPresence presence, const DockIdentity& identity, DockProbe probe) {
    portENTER_CRITICAL(&state_lock_);
    identity_ = identity;
    probe_ = probe;
    portEXIT_CRITICAL(&state_lock_);
    presence_.store(presence, std::memory_order_release);
}

DockModule Dock::Module(size_t seat) const {
    DockModule module{};
    if (seat >= kSeats) {
        return module;
    }
    module.responding = seats_[seat].responding.load(std::memory_order_acquire);
    if (!module.responding) {
        return module;
    }
    portENTER_CRITICAL(&state_lock_);
    module.descriptor_valid = seats_[seat].descriptor_valid;
    module.identity = seats_[seat].identity;
    portEXIT_CRITICAL(&state_lock_);
    return module;
}

}  // namespace micropixel::platform::candis
