#include "platform/platform.hpp"

#include <array>
#include <cinttypes>
#include <memory>
#include <optional>

#include "driver/i2c_master.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_pm.h"
#include "esp_private/esp_task_wdt.h"  // stop/restart of the task watchdog around light sleep
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/mwdt_ll.h"  // which timer group carries the interrupt watchdog
#include "hal/rwdt_ll.h"  // stage control of the RTC watchdog, which the HAL does not wrap
#include "hal/wdt_hal.h"  // the RTC watchdog IDF arms with a one-second timeout around light sleep
#include "host/ui/lvgl/square_common/square_presentation.hpp"
#include "host/ui/lvgl/square_common/square_system_ui.hpp"
#include "host/ui/lvgl/square_common/status_layer_transition.hpp"
#include "lvgl.h"
#include "platform/adapters/graphics_adapter.hpp"
#include "platform/boards/candis/battery_peripheral.hpp"
#include "platform/boards/candis/board_config.hpp"
#include "platform/boards/candis/display/display_pipeline.hpp"
#include "platform/boards/candis/dock.hpp"
#include "platform/boards/candis/haptic_actuator.hpp"
#include "platform/boards/candis/i2s_audio_sink.hpp"
#include "platform/boards/candis/platform_state.hpp"
#include "platform/boards/candis/pmic.hpp"
#include "platform/boards/candis/power_key.hpp"
#include "platform/boards/candis/presentation.hpp"
#include "platform/boards/candis/rtc_clock.hpp"
#include "platform/boards/candis/sd_card.hpp"
#include "platform/boards/candis/sensor_peripheral.hpp"
#include "platform/boards/candis/sleep_clock_state.hpp"
#include "platform/boards/candis/touch_input.hpp"
#include "platform/boards/candis/usb_cdc_console.hpp"
#include "platform/buses/i2c_executor.hpp"
#include "platform/haptics/timed_haptics_peripheral.hpp"
#include "platform/lvgl/display/scanout_stage_pool.hpp"
#include "platform/lvgl/guest_graphics_operations.hpp"
#include "platform/memory/ext_ram_bss.hpp"
#include "platform/memory/internal_ram.hpp"
#include "platform/transports/development_display_control.hpp"
#include "platform/transports/tinyusb_cdc_local_control.hpp"
#include "platform/wifi/native_wifi_radio.hpp"
#include "platform/wifi/wifi_manager.hpp"
#include "soc/efuse_reg.h"  // the stage-0 timeout multiplier the RWDT applies from EFUSE
#include "soc/rtc.h"        // rtc_clk_slow_freq_get_hz: the slow clock this build actually runs
#include "soc/timer_group_struct.h"
#include "work/background_executor.hpp"

namespace micropixel::platform {
namespace {

// Dock and module attachment pulses run at full strength; the fitted coin motor is weak below that.
constexpr uint16_t kSystemPulsePerMille = 1000U;
// A Dock device that failed its bring-up is retried every this many monitor rounds while
// the Dock keeps answering (the monitor's present period is a few hundred ms).
constexpr uint8_t kDockRetryPeriods = 8U;

namespace board_detail = candis::detail;

// RTC memory records the last step across a CPU reset while the panel and CDC are offline.
struct WakeTrace final {
    uint32_t magic{};
    uint32_t step{};
    int64_t at_us{};
    // Filled as soon as esp_light_sleep_start() returns, before anything is restored.
    uint32_t causes{};
    uint32_t connected_standby{};
    uint64_t slept_ms{};
};

constexpr uint32_t kWakeTraceMagic = 0x57414b45U;  // 'WAKE'
// RTC_NOINIT_ATTR: .bss is zeroed by the C runtime on every boot, which would erase the
// breadcrumb exactly when it is needed. This section keeps its contents across a reset.
RTC_NOINIT_ATTR WakeTrace gWakeTrace;
namespace board = candis::board;
using candis::Rail;

// The console has no panic output on this board, so the reason a run started is the only
// hint that an earlier one ended badly: a brown-out while a Dock was mated, or a panic.
const char* ResetReasonName(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:
            return "power-on";
        case ESP_RST_EXT:
            return "external pin";
        case ESP_RST_SW:
            return "software";
        case ESP_RST_PANIC:
            return "panic";
        case ESP_RST_INT_WDT:
            return "interrupt watchdog";
        case ESP_RST_TASK_WDT:
            return "task watchdog";
        case ESP_RST_WDT:
            return "watchdog";
        case ESP_RST_DEEPSLEEP:
            return "deep sleep";
        case ESP_RST_BROWNOUT:
            return "brown-out";
        case ESP_RST_SDIO:
            return "SDIO";
        case ESP_RST_USB:
            return "USB";
        case ESP_RST_JTAG:
            return "JTAG";
        case ESP_RST_EFUSE:
            return "eFuse";
        case ESP_RST_PWR_GLITCH:
            return "power glitch";
        case ESP_RST_CPU_LOCKUP:
            return "CPU lock-up";
        case ESP_RST_UNKNOWN:
        default:
            return "unknown";
    }
}

// The image builder embeds the ELF digest in the application descriptor.
void LogFirmwareIdentity() {
    constexpr char kHex[] = "0123456789abcdef";
    const auto& digest = esp_app_get_description()->app_elf_sha256;
    char text[sizeof(digest) * 2U + 1U]{};
    for (size_t i = 0; i < sizeof(digest); ++i) {
        text[2U * i] = kHex[digest[i] >> 4U];
        text[2U * i + 1U] = kHex[digest[i] & 0x0fU];
    }
    ESP_LOGI(board_detail::kTag, "running ELF SHA256: %s", text);
}

esp_err_t InitializeSharedI2c(i2c_master_bus_handle_t& bus) {
    i2c_master_bus_config_t config{};
    config.i2c_port = board::kMainI2c;
    config.sda_io_num = board::kMainI2cData;
    config.scl_io_num = board::kMainI2cClock;
    config.clk_source = I2C_CLK_SRC_DEFAULT;
    config.glitch_ignore_cnt = 7U;
    // SDA and SCL have external pull-ups.
    config.flags.enable_internal_pullup = false;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&config, &bus), board_detail::kTag, "open main I2C bus");
    return ESP_OK;
}

esp_err_t InitializeDisplay(board_detail::CandisBoardState& state, candis::CandisDisplayPipeline& pipeline) {
    if (!esp_lv_adapter_is_initialized()) {
        esp_lv_adapter_config_t adapter_config{};
        adapter_config.task_stack_size = 10240U;
        adapter_config.task_priority = ESP_LV_ADAPTER_DEFAULT_TASK_PRIORITY;
        adapter_config.task_core_id = board_detail::kLvglTaskCore;
        adapter_config.tick_period_ms = ESP_LV_ADAPTER_DEFAULT_TICK_PERIOD_MS;
#ifdef ESP_LV_ADAPTER_HAS_TICK_MODE
        adapter_config.tick_mode = ESP_LV_ADAPTER_TICK_MODE_MONOTONIC;
#endif
        adapter_config.task_min_delay_ms = ESP_LV_ADAPTER_DEFAULT_TASK_MIN_DELAY_MS;
        adapter_config.task_max_delay_ms = ESP_LV_ADAPTER_DEFAULT_TASK_MAX_DELAY_MS;
        adapter_config.stack_in_psram = false;
        adapter_config.auto_sleep.enable = false;
        adapter_config.auto_sleep.mode = ESP_LV_ADAPTER_AUTO_SLEEP_MODE_DISABLED;
        adapter_config.auto_sleep.idle_timeout_ms = ESP_LV_ADAPTER_DEFAULT_AUTO_SLEEP_TIMEOUT_MS;
        ESP_RETURN_ON_ERROR(esp_lv_adapter_init(&adapter_config), board_detail::kTag, "initialize LVGL adapter");
    }
    esp_lv_adapter_display_config_t display_config{};
    display_config.panel = pipeline.panel();
    display_config.panel_io = pipeline.panel_io();
    display_config.profile.interface = ESP_LV_ADAPTER_PANEL_IF_OTHER;
    display_config.profile.rotation = ESP_LV_ADAPTER_ROTATE_0;
    display_config.profile.hor_res = board_detail::kWidth;
    display_config.profile.ver_res = board_detail::kHeight;
    // Tearing is handled by the panel transport at frame granularity.
    display_config.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE;
    display_config.profile.buffer_height = CONFIG_MICROPIXEL_LVGL_PARTIAL_BUFFER_HEIGHT;
#ifdef CONFIG_MICROPIXEL_LVGL_PARTIAL_BUFFER_PSRAM
    display_config.profile.use_psram = true;
#else
    display_config.profile.use_psram = false;
#endif
    // Two buffers let LVGL draw while the panel reads the previous frame's shadow.
    // LVGL still waits for that transfer before the flush callback writes the shadow.
#ifdef CONFIG_MICROPIXEL_CANDIS_LVGL_DOUBLE_BUFFER
    display_config.profile.require_double_buffer = true;
#else
    display_config.profile.require_double_buffer = false;
#endif
    display_config.profile.enable_ppa_accel = true;
    display_config.profile.mono_layout = ESP_LV_ADAPTER_MONO_LAYOUT_NONE;
    lv_display_t* display = esp_lv_adapter_register_display(&display_config);
    ESP_RETURN_ON_FALSE(display != nullptr, ESP_FAIL, board_detail::kTag, "register the 480x480 display");
    ESP_RETURN_ON_ERROR(pipeline.BindLvgl(display), board_detail::kTag, "bind LVGL to the panel");
    ESP_LOGI(board_detail::kTag, "display: %s LVGL buffer(s), windows sent from the flush callback",
             display_config.profile.require_double_buffer ? "two" : "one");
    return ESP_OK;
}

void ReadHostPointer(lv_timer_t* timer) {
    auto* indev = static_cast<lv_indev_t*>(lv_timer_get_user_data(timer));
    if (lv_indev_get_mode(indev) != LV_INDEV_MODE_TIMER) {
        // LVGL only honours continue_reading in timer mode. Drain queued touch
        // boundaries together when a new press interrupts an inertial scroll.
        lv_indev_set_mode(indev, LV_INDEV_MODE_TIMER);
        // Entering timer mode installs LVGL's default callback.
        lv_timer_set_cb(timer, ReadHostPointer);
    }
    lv_indev_read_timer_cb(timer);
    lv_display_t* display = lv_indev_get_display(indev);
    if (display != nullptr && lv_display_get_screen_prev(display) == nullptr &&
        lv_indev_get_state(indev) == LV_INDEV_STATE_RELEASED) {
        // Input can be deferred during a screen animation. Once drained, the
        // next enqueued sample wakes the read timer.
        lv_timer_pause(timer);
    }
}

void ConfigurePointerReads(lv_display_t* display) {
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr; indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER && lv_indev_get_display(indev) == display) {
            if (lv_timer_t* timer = lv_indev_get_read_timer(indev); timer != nullptr) {
                lv_timer_set_cb(timer, ReadHostPointer);
            }
        }
    }
}

struct CodecProbe final {
    i2c_master_bus_handle_t bus{};
    esp_err_t status{ESP_FAIL};
};

esp_err_t ProbeCodecOnWorker(void* context) {
    auto& probe = *static_cast<CodecProbe*>(context);
    probe.status = i2c_master_probe(probe.bus, board::kCodecAddress, 100U);
    return ESP_OK;
}

// True when the codec acknowledges on the main bus while its rail is on. The rail is
// lowered again: the audio engine raises it on the first output and lowers it at idle.
// A NACK right after reset is usually the first rail ramp still settling, so it is
// retried: one transient failure must not cost audio for the whole boot.
bool ProbeCodec(candis::PowerController& power, buses::I2cExecutor& executor, i2c_master_bus_handle_t bus) {
    constexpr uint32_t kProbeAttempts = 3U;
    for (uint32_t attempt = 1U; attempt <= kProbeAttempts; ++attempt) {
        CodecProbe probe{.bus = bus};
        const bool raised = power.EnableRail(Rail::kAudio) == ESP_OK;
        const bool present =
            raised && executor.Invoke(buses::I2cExecutor::Priority::kNormal, ProbeCodecOnWorker, &probe) == ESP_OK &&
            probe.status == ESP_OK;
        if (raised) {
            (void)power.DisableRail(Rail::kAudio);
        }
        if (present) {
            return true;
        }
        ESP_LOGW(board_detail::kTag, "ES8389 probe %" PRIu32 "/%" PRIu32 " did not answer: %s", attempt, kProbeAttempts,
                 esp_err_to_name(probe.status));
        vTaskDelay(pdMS_TO_TICKS(20U));
    }
    return false;
}

class CandisBoard final : public Board, public device::Power {
   public:
    CandisBoard()
        : state_(TaskState(touch_input_)),
          graphics_context_{.engine = &state_.guest_graphics, .hooks = state_.ui.GraphicsHooks()},
          graphics_(lvgl::MakeGuestGraphicsOperations(graphics_context_)),
          presentation_(display_pipeline_, state_.guest_graphics),
          system_ui_(state_.ui, presentation_) {
        (void)candis::BeginUsbCdcEarlyLogCapture();
        state_.guest_graphics.SetPresentationHooks(state_.ui.GuestFrameHooks());
    }

    [[nodiscard]] esp_err_t Initialize(BoardContext& context) override;
    void BindBackgroundExecutor(work::BackgroundExecutor& executor) override;

    // A short press of PWRON reaches the Host through here as a power-button click: the
    // Host decides whether it puts a running board to sleep or wakes a sleeping one.
    void SetPowerButtonSink(device::PowerButtonSink sink, void* context) override {
        power_key_.SetShortPressSink(sink, context);
    }

    // PWRON is the sleep/wake key, not a power-off key. A six-second hold switches the
    // PMU off by itself, and the Host's PowerOff() remains for its own shutdown requests.
    void SetPowerOffButtonSink(device::PowerOffButtonSink sink, void* context) override {
        (void)sink;
        (void)context;
    }

    // The board wakes from light sleep on PWRON and on a USB supply being plugged in, so
    // the Host's idle timeout ends in sleep. The Host owns the timeout and counts it only
    // while the battery report says that no external supply is connected.
    [[nodiscard]] device::IdlePowerAction GetIdlePowerAction() const override {
        return device::IdlePowerAction::kSleep;
    }

    [[nodiscard]] std::expected<void, device::PowerError> EnterLowPower() override;

    [[noreturn]] void PowerOff() override;

   private:
    // Screen and Dock power sequencing is shared by both standby modes.
    [[nodiscard]] std::expected<void, device::PowerError> SleepCycle();
    [[nodiscard]] esp_err_t WaitInConnectedStandby(bool& restore_watchdog_armed);
    [[nodiscard]] esp_err_t WaitInLightSleep(bool& restore_watchdog_armed);
    // Restarts what the sleep cycle stopped: the expansion monitor and the battery job.
    void RestorePeripheralsAfterSleep();
    static void DeferredRestoreEntry(void* context);
    static board_detail::CandisBoardState& TaskState(candis::CandisTouchInput& input) {
        static MICROPIXEL_EXT_RAM_BSS board_detail::CandisBoardState state(input);
        return state;
    }

    [[nodiscard]] esp_err_t InitializePeripherals(BoardContext& context);
    [[nodiscard]] esp_err_t InitializeHmi();
    // The Dock is not announced by a pin: the expansion monitor watches its descriptor
    // address and calls back when a Dock arrives or leaves. The devices behind the
    // connector are brought up and taken down with it.
    void StartDock();
    void BringDockUp(candis::DockPresence presence, const candis::DockIdentity& identity);
    void TakeDockDown();
    // One full-strength pulse when a module seats on a slot, so an attachment is felt.
    void ModuleSeated(uint8_t address);
    static void DockChanged(void* context, candis::DockPresence presence, const candis::DockIdentity& identity);
    static void DockStillPresent(void* context);
    static void ModuleChanged(void* context, uint8_t address, bool present);
    [[nodiscard]] const char* DescribeDock() const;
    [[nodiscard]] esp_err_t Register(BoardContext& context);
    [[nodiscard]] const char* DescribeInertial() const;

    std::optional<BoardRegistration> registration_{};
    i2c_master_bus_handle_t i2c_bus_{};
    buses::I2cExecutor i2c_executor_{};
    candis::CandisTouchInput touch_input_{board_detail::kWidth, board_detail::kHeight};
    candis::PanelTransport transport_{};
    candis::CandisDisplayPipeline display_pipeline_{transport_, static_cast<uint32_t>(board_detail::kWidth),
                                                    static_cast<uint32_t>(board_detail::kHeight)};
    candis::PowerController power_{};
    candis::PowerKey power_key_{i2c_executor_};
    // Stop polling before destroying the borrowed power key.
    candis::BatteryPeripheral battery_{power_.pmic()};
    candis::RtcClock rtc_clock_{};
    candis::Dock dock_{power_};
    candis::SensorPeripheral sensors_{};
    candis::Es8389AudioSink audio_output_{};
    candis::MotorActuator motor_{power_};
    haptics::TimedHapticsPeripheral haptics_{motor_, MICROPIXEL_HAPTICS_CAP_VARIABLE_STRENGTH};
    board_detail::CandisBoardState& state_;
    lvgl::GuestGraphicsOperationsContext graphics_context_{};
    adapters::GraphicsAdapter graphics_;
    candis::CandisPresentation presentation_;
    host_ui::lvgl::square_common::SquareSystemUi system_ui_;
    wifi::NativeWifiRadio wifi_radio_{};
    wifi::WifiManager wifi_{wifi_radio_};
    bool codec_present_{};
    // Cache/ICM clock gates as the boot path left them, restored after every standby
    // cycle: a degraded instruction-fetch clock is the one state that survives an App
    // restart and only a reboot clears it.
    candis::SleepClockState boot_clocks_{};
    // The PM configuration the board runs awake with, captured before the first standby
    // so a failed restore can never become the next cycle's baseline.
    esp_pm_config_t awake_clocks_{};
    bool awake_clocks_known_{};
    bool motor_ready_{};
    const char* card_state_{"unchecked"};
    // The name from the Dock's own descriptor, empty while none is attached.
    std::array<char, 33U> dock_name_{};
    bool dock_devices_up_{};
    // Per-device bring-up state for the connected Dock, so one device's success never
    // hides the other's failure and a failed one is retried while the Dock stays.
    bool imu_ready_{};
    bool imu_attempted_{};
    bool card_ready_{};
    // The slot reached a final answer for this connection: a bound card, or an empty or
    // refused medium. Only a transient failure leaves it unset, and only that is retried.
    bool card_settled_{};
    uint8_t dock_retry_ticks_{};
    // The card slot finished every transaction at the last TakeDockDown(). While it did
    // not, the expansion rail stays up: cutting it would be a powered card pull mid-write.
    bool card_drained_{true};
    // The expansion monitor is running (it is stopped for a sleep and restarted after it).
    bool dock_started_{};
    // The Dock is being re-adopted after a sleep: no attach pulses for what never left.
    bool wake_reattach_{};
    // Posted through the background executor so a wake is not held up by the Dock.
    work::BackgroundExecutor* background_{};
    StaticSemaphore_t restore_done_storage_{};
    SemaphoreHandle_t restore_done_{xSemaphoreCreateBinaryStatic(&restore_done_storage_)};
    bool restore_submitted_{};  // Host power task only.
    // The Host took its App storage at boot; a card that appears later cannot replace it.
    bool storage_published_{};
};

esp_err_t CandisBoard::Initialize(BoardContext& context) {
    presentation_.BindAudioEngine(context.AudioEngine());
    ESP_RETURN_ON_ERROR(candis::InitializeUsbCdcConsole(), board_detail::kTag, "initialize USB CDC console");
    ESP_RETURN_ON_FALSE(memory::IsInternalObject(*this) && memory::IsInternalObject(transport_) &&
                            memory::IsInternalObject(display_pipeline_) && memory::IsInternalObject(touch_input_),
                        ESP_ERR_INVALID_STATE, board_detail::kTag, "board control objects left internal RAM");
    LogFirmwareIdentity();

    ESP_RETURN_ON_ERROR(InitializeSharedI2c(i2c_bus_), board_detail::kTag, "open main I2C bus");
    ESP_RETURN_ON_ERROR(i2c_executor_.Initialize(), board_detail::kTag, "start shared I2C executor");
    ESP_RETURN_ON_ERROR(power_.Attach(i2c_bus_, i2c_executor_), board_detail::kTag, "attach TG28 PMU");
    // One read-only view of the PMU as the firmware found it, before any rail moves. It
    // shows what the previous firmware left on; the next line switches that off again.
    power_.LogDiagnostics();
    ESP_RETURN_ON_ERROR(power_.RestoreOutputDefaults(), board_detail::kTag, "restore PMU output enables");
    // No timer or interrupt reaches the PMU yet, so the calling task may use the chip
    // directly, as Attach() did.
    ESP_RETURN_ON_ERROR(power_key_.Start(power_.pmic().chip()), board_detail::kTag, "arm the power key");
    const esp_err_t status = InitializePeripherals(context);
    if (status != ESP_OK) {
        battery_.StopMonitoring();
        power_key_.Stop();
    }
    return status;
}

esp_err_t CandisBoard::InitializePeripherals(BoardContext& context) {
    ESP_RETURN_ON_ERROR(power_.EnableRail(Rail::kDisplay), board_detail::kTag, "enable display rail");
    // The RTC seeds the system clock before the UI and the network stack come up.
    rtc_clock_.Initialize(i2c_bus_, i2c_executor_);

    ESP_RETURN_ON_ERROR(InitializeHmi(), board_detail::kTag, "bring up display, touch and system UI");
    // Before the first sleep can release the PMU line: the charge faults it acknowledges
    // on the way out are handed to the battery policy, which keeps them across the sleep.
    power_key_.SetLatchedFaultSink(
        [](void* context, uint32_t bits) { static_cast<candis::BatteryPeripheral*>(context)->NoteLatchedFaults(bits); },
        &battery_);
    ESP_RETURN_ON_ERROR(battery_.StartMonitoring(candis::PowerKey::PollOnExecutor, &power_key_), board_detail::kTag,
                        "start battery monitoring");

    codec_present_ = ProbeCodec(power_, i2c_executor_, i2c_bus_);
    if (codec_present_) {
        const esp_err_t codec_status = audio_output_.Configure(i2c_bus_, i2c_executor_);
        if (codec_status != ESP_OK) {
            ESP_LOGW(board_detail::kTag, "ES8389 control bus unavailable: %s", esp_err_to_name(codec_status));
            codec_present_ = false;
        }
    } else {
        ESP_LOGW(board_detail::kTag, "ES8389 did not acknowledge; audio is unavailable for this boot");
    }
    // The actuator is on the core board: its PWM is configured once, and it drives the
    // motor supply only while a pulse plays, so it does not wait for a Dock.
    const esp_err_t motor = haptics_.Initialize();
    motor_ready_ = motor == ESP_OK;
    if (!motor_ready_) {
        ESP_LOGW(board_detail::kTag, "vibration motor unavailable: %s", esp_err_to_name(motor));
    }
    StartDock();

    ESP_RETURN_ON_ERROR(
        state_.development_display.Start(touch_input_, state_.local_control, board_detail::kWidth,
                                         board_detail::kHeight, transports::DevelopmentCaptureHook::For(presentation_)),
        board_detail::kTag, "start USB screen capture and local control");
    ESP_LOGI(board_detail::kTag, "self-test: display=ST7801N touch=%s rtc=%s codec=%s dock=%s imu=%s motor=%s card=%s",
             touch_input_.protocol(), rtc_clock_.available() ? "ready" : "unavailable",
             codec_present_ ? "acknowledged" : "absent", DescribeDock(), DescribeInertial(),
             motor_ready_ ? "ready" : "unavailable", card_state_);
    // Logged here rather than at entry: the USB console comes up a few seconds into the
    // boot and the earliest records of a fresh session can be lost.
    ESP_LOGI(board_detail::kTag, "reset reason: %s", ResetReasonName(esp_reset_reason()));
    if (gWakeTrace.magic == kWakeTraceMagic) {
        // Step 11 is the end of the restore: reaching it means this half of the cycle did
        // finish, so the earlier run ended somewhere after it.
        if (gWakeTrace.step < 11U) {
            ESP_LOGW(board_detail::kTag,
                     "the previous low-power cycle did not complete: last wake step %" PRIu32 " at %" PRId64
                     " us; slept %" PRIu64 " ms, wake causes 0x%08" PRIx32,
                     gWakeTrace.step, gWakeTrace.at_us, gWakeTrace.slept_ms, gWakeTrace.causes);
        } else {
            ESP_LOGI(board_detail::kTag, "the previous wake path completed at %" PRId64 " us", gWakeTrace.at_us);
        }
        gWakeTrace.magic = 0U;
    }
    // Snapshot the clock tree as the boot path left it; every standby restore is
    // compared against this.
    boot_clocks_ = candis::ReadSleepClockState();
    candis::LogSleepClockState("boot", boot_clocks_);
    return Register(context);
}

esp_err_t CandisBoard::InitializeHmi() {
    ESP_RETURN_ON_ERROR(display_pipeline_.InitializePanel(), board_detail::kTag, "initialize ST7801N panel");
    ESP_RETURN_ON_ERROR(touch_input_.Initialize(i2c_bus_, i2c_executor_), board_detail::kTag,
                        "initialize CST9220 touch");
    ESP_RETURN_ON_ERROR(touch_input_.Start(), board_detail::kTag, "arm touch interrupt");

    ESP_RETURN_ON_ERROR(InitializeDisplay(state_, display_pipeline_), board_detail::kTag, "initialize LVGL display");
    const uint32_t frame_bytes =
        static_cast<uint32_t>(board_detail::kWidth) * static_cast<uint32_t>(board_detail::kHeight) * 2U;
    ESP_RETURN_ON_ERROR(lvgl::ScanoutStagePool::Instance().Initialize(frame_bytes, board_detail::kScanoutStageSlots),
                        board_detail::kTag, "initialize scanout stage pool");
    lv_display_t* display = display_pipeline_.display();
    ESP_RETURN_ON_ERROR(state_.guest_graphics.Initialize(display, nullptr, display_pipeline_.DirectScanout()),
                        board_detail::kTag, "initialize Guest graphics");

    if (esp_lv_adapter_lock(-1) != ESP_OK) {
        return ESP_FAIL;
    }
    esp_err_t status = state_.ui.InitializeLocked(display);
    if (status == ESP_OK) {
        ConfigurePointerReads(display);
        status = display_pipeline_.ShowStartupFrameLocked();
    }
    if (status == ESP_OK) {
        const esp_err_t submit_status = display_pipeline_.StartUiSubmissionLocked();
        if (submit_status != ESP_OK) {
            ESP_LOGW(board_detail::kTag, "UI scanout task unavailable: %s", esp_err_to_name(submit_status));
        }
    }
    esp_lv_adapter_unlock();
    ESP_RETURN_ON_ERROR(status, board_detail::kTag, "present startup screen");
    return esp_lv_adapter_start();
}

void CandisBoard::StartDock() {
    // A Dock on the connector is reported before Start() returns, so its devices are up
    // before the Host publishes them.
    const candis::Dock::Callbacks callbacks{.dock_changed = DockChanged,
                                            .module_changed = ModuleChanged,
                                            .dock_still_present = DockStillPresent,
                                            .context = this};
    const esp_err_t status = dock_.Start(callbacks);
    if (status != ESP_OK) {
        // The rest of the board is unaffected: the Dock's channels stay behind "not found".
        ESP_LOGE(board_detail::kTag, "expansion connector monitor unavailable: %s", esp_err_to_name(status));
        return;
    }
    dock_started_ = true;
}

void CandisBoard::DockChanged(void* context, candis::DockPresence presence, const candis::DockIdentity& identity) {
    auto& board = *static_cast<CandisBoard*>(context);
    if (presence == candis::DockPresence::kAbsent) {
        board.TakeDockDown();
        return;
    }
    board.BringDockUp(presence, identity);
}

void CandisBoard::ModuleChanged(void* context, uint8_t address, bool present) {
    if (present) {
        static_cast<CandisBoard*>(context)->ModuleSeated(address);
    }
}

void CandisBoard::DockStillPresent(void* context) {
    // Every poll round while the Dock answers: whatever did not come up earlier in this
    // connection gets another try, with the backoff below so a dead device is not
    // hammered at the monitor's period. The presence is taken from the monitor, never
    // assumed: a Dock it rejected (bad CRC, foreign identity) keeps answering at the
    // descriptor address, and must not be driven as if it were identified.
    auto& board = *static_cast<CandisBoard*>(context);
    const candis::DockPresence presence = board.dock_.presence();
    if (presence != candis::DockPresence::kIdentified && presence != candis::DockPresence::kUnprogrammed) {
        return;
    }
    if (board.imu_ready_ && board.card_settled_) {
        return;
    }
    if (++board.dock_retry_ticks_ < kDockRetryPeriods) {
        return;
    }
    board.dock_retry_ticks_ = 0U;
    board.BringDockUp(presence, board.dock_.identity());
}

void CandisBoard::ModuleSeated(uint8_t address) {
    if (!motor_ready_ || wake_reattach_) {
        return;
    }
    const int32_t pulse = haptics_.Play(haptics::TimedHapticsPeripheral::kChannel, kSystemPulsePerMille, 120U);
    ESP_LOGI(board_detail::kTag, "module 0x%02x seated pulse: %s", address,
             pulse == MICROPIXEL_STATUS_OK ? "requested" : "rejected");
}

void CandisBoard::BringDockUp(candis::DockPresence presence, const candis::DockIdentity& identity) {
    if (presence == candis::DockPresence::kRejected) {
        // Something answers on the connector that this firmware will not drive.
        return;
    }
    const bool first_attempt = !dock_devices_up_ && !imu_attempted_ && !card_settled_;
    if (!first_attempt && imu_ready_ && card_settled_) {
        return;  // everything this connection can bring up is up
    }
    dock_name_ = identity.name;
    if (first_attempt) {
        ESP_LOGI(board_detail::kTag, "bringing the Dock's devices up: %s", candis::Dock::Describe(presence));
        // The Dock is announced once per connection, on the first attempt, whatever the
        // outcome of the devices: a retry that succeeds later is not an arrival.
        if (motor_ready_ && !wake_reattach_) {
            // A short pulse when the Dock is ready; it is also the only motor activity
            // before an App asks for haptics. A Dock that only slept with the board is not
            // announced again.
            const int32_t pulse = haptics_.Play(haptics::TimedHapticsPeripheral::kChannel, kSystemPulsePerMille, 160U);
            ESP_LOGI(board_detail::kTag, "Dock ready pulse: %s",
                     pulse == MICROPIXEL_STATUS_OK ? "requested" : "rejected");
        }
    }
    // Each device is retried on its own: one coming up must not hide the other's failure,
    // and a failure must not stop the other from being retried.
    if (!imu_ready_) {
        imu_attempted_ = true;
        const esp_err_t inertial = sensors_.Initialize(i2c_bus_, i2c_executor_);
        if (inertial != ESP_OK) {
            ESP_LOGW(board_detail::kTag, "BMI270 setup could not complete: %s (retried while the Dock stays)",
                     esp_err_to_name(inertial));
        } else {
            imu_ready_ = true;
            if (!wake_reattach_) {
                // The startup sample is a boot diagnostic; a Dock that only slept with the
                // board does not need it and it costs four I2C round trips on the wake path.
                sensors_.LogStartupSample();
            }
        }
    }
    // The card rides the expansion switch the Dock monitor keeps raised. The outcomes are
    // kept apart: a bound card, an empty socket, a medium the mount cannot take (another
    // card, or one whose geometry changed), and a transient failure. Only the transient
    // one is retried; the Host's storage object outlives the card in every case and
    // answers "unavailable" while nothing is bound to it.
    if (!card_ready_ && !card_settled_) {
        const auto card = state_.card.Initialize();
        if (card == candis::SdCard::Presence::kBound) {
            card_ready_ = true;
            card_settled_ = true;
            card_state_ = "ready";
            if (!storage_published_) {
                // The Host takes the storage set once, at boot.
                ESP_LOGW(board_detail::kTag, "card ready, but the App Store keeps the storage set published at boot");
            }
        } else if (card.has_value()) {
            // Empty socket, or a medium this mount refuses. Neither changes while the Dock
            // stays (the refused cases logged their own reason), so they are not retried.
            card_settled_ = true;
            card_state_ = *card == candis::SdCard::Presence::kEmpty ? "none" : "refused";
        } else {
            card_state_ = "unavailable";
            ESP_LOGW(board_detail::kTag, "card slot not ready: %s (retried while the Dock stays)",
                     esp_err_to_name(card.error()));
        }
    }
    dock_devices_up_ = imu_ready_ || card_ready_ || card_settled_;
    // The battery sits on the Dock; its presence changes with the connector, and the
    // supply state may have moved while the contacts were apart.
    battery_.RefreshSoon();
    ESP_LOGI(board_detail::kTag, "Dock devices up: imu=%s motor=%s card=%s", DescribeInertial(),
             motor_ready_ ? "ready" : "unavailable", card_state_);
    if (!imu_ready_ || !card_settled_) {
        ESP_LOGW(board_detail::kTag, "Dock bring-up incomplete; the failed devices are retried on the next poll");
    }
}

void CandisBoard::TakeDockDown() {
    const bool had_devices = dock_devices_up_;
    dock_devices_up_ = false;
    dock_retry_ticks_ = 0U;
    dock_name_.fill('\0');
    imu_ready_ = imu_attempted_ = false;
    card_ready_ = card_settled_ = false;
    card_state_ = "none";
    if (!had_devices) {
        card_drained_ = state_.card.Release();  // A failed initial probe may still own a slot.
        return;
    }
    if (motor_ready_) {
        (void)haptics_.Stop(haptics::TimedHapticsPeripheral::kChannel);
    }
    sensors_.Release();
    card_drained_ = state_.card.Release();
    battery_.RefreshSoon();
    ESP_LOGI(board_detail::kTag, "the Dock's devices are down; the expansion switch stays on for a new Dock");
    if (!card_drained_) {
        ESP_LOGW(board_detail::kTag, "card traffic is still in flight; the expansion rail must stay up until it ends");
    }
}

const char* CandisBoard::DescribeDock() const {
    switch (dock_.presence()) {
        case candis::DockPresence::kIdentified:
            return dock_name_.data();
        case candis::DockPresence::kUnprogrammed:
            return "unprogrammed";
        case candis::DockPresence::kRejected:
            return "rejected";
        case candis::DockPresence::kAbsent:
            return "not found";
    }
    return "not found";
}

const char* CandisBoard::DescribeInertial() const {
    if (sensors_.acceleration_available() && sensors_.angular_velocity_available()) {
        return "accel+gyro";
    }
    return sensors_.acceleration_available()       ? "accel only"
           : sensors_.angular_velocity_available() ? "gyro only"
                                                   : "unavailable";
}

esp_err_t CandisBoard::Register(BoardContext& context) {
    // Construct in the board's PSRAM storage, without a stack-sized registry copy.
    BoardRegistration& registration = registration_.emplace(device::BoardInfo{
        .board = "Candis",
        .host_chip = "ESP32-S31",
        .firmware_target = "candis",
        .wifi_coprocessor = "Native ESP32-S31",
        .touch_controller = "CST9220",
        .display =
            {
                .driver = "ST7801N",
                .interface = "QSPI",
                .pixel_format = "RGB565",
                .width_pixels = static_cast<uint32_t>(board_detail::kWidth),
                .height_pixels = static_cast<uint32_t>(board_detail::kHeight),
                .refresh_rate_hz = board::kDisplayRefreshRateHz,
            },
        .graphics_acceleration = "PPA + DMA2D",
    });
    registration.SetGraphics(graphics_);
    registration.SetInput(state_.ui.Input());
    if (!codec_present_) {
        // Do not let one boot-time NACK remove audio until the next reboot: probe again
        // here (the rail and the I2C bus have had the whole start-up to settle) and only
        // then decide whether the channel is published.
        codec_present_ = ProbeCodec(power_, i2c_executor_, i2c_bus_);
        if (codec_present_) {
            const esp_err_t codec_status = audio_output_.Configure(i2c_bus_, i2c_executor_);
            if (codec_status != ESP_OK) {
                ESP_LOGW(board_detail::kTag, "ES8389 control bus unavailable: %s", esp_err_to_name(codec_status));
                codec_present_ = false;
            } else {
                ESP_LOGI(board_detail::kTag, "ES8389 answered on the late probe; audio is registered");
            }
        }
    }
    if (codec_present_) {
        registration.SetAudioOutput(audio_output_, audio_output_.SampleRate(), &power_);
    }
    registration.SetBattery(battery_);
    registration.SetWifi(wifi_);
    registration.SetPower(*this);
    registration.SetLocalControl(state_.local_control);
    registration.SetSystemUi(system_ui_);
    if (device::BlockStorage* card = state_.card.storage(); card != nullptr) {
        // The card is the user's: the App Store mounts it as downloaded-App storage and
        // never formats it without a confirmation in the System settings.
        registration.SetAppStorage(*card, 0U, /*removable=*/true);
        storage_published_ = true;
    }
    // The inertial channels are published in every boot: a Dock mated later fills them
    // in, and until then they answer "not found" like any absent device.
    bool registered = true;
    registered =
        registration.AddSensor(sensors_, candis::SensorPeripheral::kAcceleration, "BMI270 accelerometer") && registered;
    registered =
        registration.AddSensor(sensors_, candis::SensorPeripheral::kAngularVelocity, "BMI270 gyroscope") && registered;
    if (motor_ready_) {
        registered =
            registration.AddHaptics(haptics_, haptics::TimedHapticsPeripheral::kChannel, "Dock vibration motor") &&
            registered;
    }
    ESP_RETURN_ON_FALSE(registered, ESP_ERR_INVALID_STATE, board_detail::kTag,
                        "a peripheral channel was rejected by the device registry");
    ESP_RETURN_ON_FALSE(context.Publish(registration), ESP_ERR_INVALID_STATE, board_detail::kTag,
                        "publish the Candis board registration");
    return ESP_OK;
}

void CandisBoard::BindBackgroundExecutor(work::BackgroundExecutor& executor) {
    background_ = &executor;
    state_.ui.BindBackgroundExecutor(executor);
    state_.guest_graphics.BindBackgroundExecutor(executor);
    touch_input_.BindBackgroundExecutor(executor);
    wifi_.BindBackgroundExecutor(executor);
}

std::expected<void, device::PowerError> CandisBoard::EnterLowPower() { return SleepCycle(); }

namespace {
// Called from the wake path, where nothing can be logged; the value is printed by the
// next boot if the wake does not complete.
void WakeStep(uint32_t step) {
    gWakeTrace.step = step;
    gWakeTrace.at_us = esp_timer_get_time();
}

// esp_light_sleep_start() arms the RTC watchdog itself, with a one second timeout, unless the
// watchdog is already enabled; an enabled one it leaves alone. The wake on this board can
// take longer than one second (PSRAM, the PLLs, the other core), and the watchdog then
// resets the chip instead of letting the wake finish: every sleep came back as a cold boot
// with "reset reason: watchdog".
//
// The watchdog is therefore armed here, before the sleep, with a bounded timeout and the
// hardware's pause-in-sleep set: the counter stands still for the whole sleep, however long,
// and only runs again from the instant the chip starts to wake. That closes the one gap the
// post-return arming could not: a hang inside IDF's own PSRAM/clock/other-core restore, before
// esp_light_sleep_start() ever returns, now resets the chip instead of leaving a black screen.
void TakeRtcWatchdogBeforeSleep() {
    // Ticks for the wake itself, from the slow clock in use (the internal RC, ~136 kHz, on
    // this build). rwdt_ll_config_stage applies the EFUSE stage-0 multiplier itself; the
    // count is rounded down to a multiple of it so the window is never shorter than asked.
    constexpr uint32_t kWakeSeconds = 3U;
    const uint32_t slow_hz = rtc_clk_slow_freq_get_hz();
    const uint32_t multiplier = 2U << REG_GET_FIELD(EFUSE_RD_REPEAT_DATA1_REG, EFUSE_WDT_DELAY_SEL);
    const uint32_t ticks = kWakeSeconds * slow_hz / multiplier * multiplier;
    wdt_hal_context_t context = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&context);
    wdt_hal_disable(&context);
    rwdt_ll_config_stage(context.rwdt_dev, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
    for (uint32_t stage = 1U; stage < 4U; ++stage) {
        rwdt_ll_disable_stage(context.rwdt_dev, static_cast<wdt_stage_t>(stage));
    }
    rwdt_ll_set_pause_in_sleep_en(context.rwdt_dev, true);
    wdt_hal_feed(&context);
    wdt_hal_enable(&context);
    wdt_hal_write_protect_enable(&context);
}

// The chip is awake and esp_light_sleep_start() has returned: the first timeout did its job.
// Re-fed and stretched for the restore that follows (PSRAM relock, the panel, the Dock's
// IMU), which is longer than the wake itself.
void ReleaseRtcWatchdogAfterSleep() {
    constexpr uint32_t kWakeRestoreSeconds = 8U;
    const uint32_t slow_hz = rtc_clk_slow_freq_get_hz();
    const uint32_t multiplier = 2U << REG_GET_FIELD(EFUSE_RD_REPEAT_DATA1_REG, EFUSE_WDT_DELAY_SEL);
    const uint32_t ticks = kWakeRestoreSeconds * slow_hz / multiplier * multiplier;
    wdt_hal_context_t context = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&context);
    rwdt_ll_config_stage(context.rwdt_dev, WDT_STAGE0, ticks, WDT_STAGE_ACTION_RESET_SYSTEM);
    rwdt_ll_set_pause_in_sleep_en(context.rwdt_dev, false);
    wdt_hal_feed(&context);
    wdt_hal_enable(&context);
    wdt_hal_write_protect_enable(&context);
}

// Ends the restore watchdog once the board is back: the Host is running again and its
// own task and interrupt watchdogs take over.
void FinishRtcWatchdogAfterWake() {
    wdt_hal_context_t context = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&context);
    rwdt_ll_disable_stage(context.rwdt_dev, WDT_STAGE0);
    rwdt_ll_set_pause_in_sleep_en(context.rwdt_dev, false);
    wdt_hal_feed(&context);
    wdt_hal_disable(&context);
    wdt_hal_write_protect_enable(&context);
}

// The interrupt watchdog is fed from the FreeRTOS tick hook, which does not run while the
// chip sleeps, and IDF leaves it running across a light sleep on this target. With the RTC
// watchdog out of the way it was the one resetting the chip: "reset reason: interrupt
// watchdog". Its stages stay configured while it is disabled, so the wake only has to
// enable and feed it again; the next tick feeds it as usual.
constexpr wdt_inst_t kInterruptWatchdog = TIMG_LL_GET(INST_NUM) > 1 ? WDT_MWDT1 : WDT_MWDT0;

wdt_hal_context_t InterruptWatchdog() {
    wdt_hal_context_t context{};
    context.inst = kInterruptWatchdog;
    context.mwdt_dev = kInterruptWatchdog == WDT_MWDT1 ? &TIMERG1 : &TIMERG0;
    return context;
}

void StopInterruptWatchdog() {
    wdt_hal_context_t context = InterruptWatchdog();
    wdt_hal_write_protect_disable(&context);
    wdt_hal_disable(&context);
    wdt_hal_write_protect_enable(&context);
}

void StartInterruptWatchdog() {
    wdt_hal_context_t context = InterruptWatchdog();
    wdt_hal_write_protect_disable(&context);
    wdt_hal_feed(&context);
    wdt_hal_enable(&context);
    wdt_hal_write_protect_enable(&context);
}

// The station control block also exists while scanning or between associations.
esp_err_t GetStationRunning(bool& running) {
    wifi_ap_record_t ap{};
    const esp_err_t status = esp_wifi_sta_get_ap_info(&ap);
    running = status == ESP_OK || status == ESP_ERR_WIFI_NOT_CONNECT;
    if (running || status == ESP_ERR_WIFI_NOT_INIT || status == ESP_ERR_WIFI_NOT_STARTED ||
        status == ESP_ERR_WIFI_CONN) {
        return ESP_OK;
    }
    return status;
}
}  // namespace

esp_err_t CandisBoard::WaitInConnectedStandby(bool& restore_watchdog_armed) {
    // Every failure here used to skip the standby outright: the panel and the Dock were
    // already down, the Host read it as "sleep rejected", and the board looked like it woke
    // by itself the instant the screen went off. Falling back to light sleep keeps the
    // cycle honest — it is also the lower-current of the two, so a failure costs power
    // rather than behaviour.
    wifi_ps_type_t saved_ps{};
    esp_err_t ps_status = esp_wifi_get_ps(&saved_ps);
    if (ps_status != ESP_OK) {
        ESP_LOGW(board_detail::kTag, "cannot read the Wi-Fi power-save policy (%s); sleeping instead of standing by",
                 esp_err_to_name(ps_status));
        return WaitInLightSleep(restore_watchdog_armed);
    }
    const bool change_ps = saved_ps == WIFI_PS_NONE;
    if (change_ps) {
        // MAX_MODEM wakes for the beacon and the DTIM window only, where MIN_MODEM also
        // stays up between them. The screen is off and nothing on this board needs the
        // link inside a beacon interval, so the radio's duty cycle is the whole point of
        // this standby. A failed switch falls back to light sleep rather than skipping.
        ps_status = esp_wifi_set_ps(WIFI_PS_MAX_MODEM);
        if (ps_status != ESP_OK) {
            ESP_LOGW(board_detail::kTag, "cannot enable station modem sleep (%s); sleeping instead of standing by",
                     esp_err_to_name(ps_status));
            return WaitInLightSleep(restore_watchdog_armed);
        }
    }

    esp_pm_config_t saved_clocks{};
    // Automatic light sleep while the station stays associated, with GPIO0 left alone: the
    // PWRON line stays an ordinary edge interrupt and the periodic task recheck in
    // WaitForConnectedWake() is what notices a press (a timer wake, not a level wake). The
    // earlier attempt tied this to PrepareForLightSleep()'s level-wake arming, and that
    // coupling was the failure: GPIO0 is the shared open-drain TG28/RX8130CE line, so the
    // arming refused while it was held low and the sleep was switched off (35 mA), while the
    // level wake sharing the edge interrupt type produced spurious screen-on. Keep the two
    // independent; the keyboard latency of the recheck is the price and is tuned separately.
    const esp_pm_config_t standby_clocks{
        .max_freq_mhz = 240,
        .min_freq_mhz = CONFIG_XTAL_FREQ,
        .light_sleep_enable = true,
    };
    candis::LogSleepClockState("standby entry", candis::ReadSleepClockState());
#ifdef MICROPIXEL_CANDIS_RETAIN_PSRAM_CLOCK
    // Hold the XTAL domain for the whole standby, exactly as the link-less light sleep does.
    // psram_sleep_clock.h only keeps the calibrated MPLL when both the HP and the LP sleep
    // XTAL retention bits are set; without this reference the automatic sleep in this path
    // would enter with the PLL retention silently inactive.
    const esp_err_t xtal = esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL, ESP_PD_OPTION_ON);
    if (xtal != ESP_OK) {
        ESP_LOGW(board_detail::kTag, "XTAL domain not retained for the standby: %s", esp_err_to_name(xtal));
    }
#endif
    // Remember the first configuration this boot ran with, and restore that rather than
    // whatever was current: a failed restore would otherwise leave 240/XTAL in place and
    // the next cycle would adopt it as the new baseline, capping the CPU until a reboot.
    esp_err_t clock_status = esp_pm_get_configuration(&saved_clocks);
    if (clock_status == ESP_OK && !awake_clocks_known_) {
        awake_clocks_ = saved_clocks;
        awake_clocks_known_ = true;
    } else if (clock_status == ESP_OK && awake_clocks_known_) {
        saved_clocks = awake_clocks_;
    }
    if (clock_status == ESP_OK) {
        clock_status = esp_pm_configure(&standby_clocks);
    }
    if (clock_status != ESP_OK) {
        ESP_LOGW(board_detail::kTag, "connected standby using current CPU clock: %s", esp_err_to_name(clock_status));
    } else {
        candis::LogSleepClockState("standby DFS", candis::ReadSleepClockState());
    }

    WakeStep(3U);
    const int64_t started_us = esp_timer_get_time();
    esp_err_t status = power_key_.WaitForConnectedWake();
    gWakeTrace.slept_ms = static_cast<uint64_t>(esp_timer_get_time() - started_us) / 1000U;
    WakeStep(4U);
    if (clock_status == ESP_OK) {
        esp_err_t restore = esp_pm_configure(&saved_clocks);
        if (restore != ESP_OK) {
            // One retry: the first restore after a wake races the Wi-Fi stack's own PM
            // lock activity, and a failure here must not silently cap the CPU.
            vTaskDelay(pdMS_TO_TICKS(10U));
            restore = esp_pm_configure(&saved_clocks);
        }
        if (restore != ESP_OK) {
            ESP_LOGE(board_detail::kTag, "CPU clock restore failed: %s", esp_err_to_name(restore));
            status = restore;
        }
        candis::LogSleepClockState("standby restored", candis::ReadSleepClockState());
        // The transition reprograms the whole clock tree. Put the cache/ICM gates back to
        // the boot value: a degraded instruction-fetch clock only shows up as slow Guest
        // AOT code (executing from PSRAM), and survives App restarts until a reboot.
        if (candis::RestoreSleepCacheGates(boot_clocks_)) {
            candis::LogSleepClockState("standby gates restored", candis::ReadSleepClockState());
        }
    }
    if (change_ps) {
        const esp_err_t restore = esp_wifi_set_ps(saved_ps);
        if (restore != ESP_OK) {
            ESP_LOGE(board_detail::kTag, "Wi-Fi power-save restore failed: %s", esp_err_to_name(restore));
            status = restore;
        }
    }
#ifdef MICROPIXEL_CANDIS_RETAIN_PSRAM_CLOCK
    // Symmetric release of this cycle's XTAL reference.
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL, ESP_PD_OPTION_OFF));
#endif
    return status;
}

esp_err_t CandisBoard::WaitInLightSleep(bool& restore_watchdog_armed) {
    esp_err_t status = ESP_OK;
    constexpr uint32_t kSleepAttempts = 3U;
    for (uint32_t attempt = 1U; attempt <= kSleepAttempts; ++attempt) {
        status = power_key_.PrepareForLightSleep();
        if (status == ESP_ERR_SLEEP_REJECT) {
            ESP_LOGI(board_detail::kTag, "wake event arrived during sleep entry");
            status = ESP_OK;
            break;
        }
        if (status != ESP_OK) {
            ESP_LOGE(board_detail::kTag, "wake source preparation failed: %s", esp_err_to_name(status));
            break;
        }
        WakeStep(3U);  // wake sources armed, about to sleep
        ESP_LOGI(board_detail::kTag, "entering light sleep on PWRON or VBUS insertion (attempt %" PRIu32 ")", attempt);
#ifdef MICROPIXEL_CANDIS_RETAIN_PSRAM_CLOCK
        status = esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL, ESP_PD_OPTION_ON);
        if (status != ESP_OK) {
            ESP_LOGE(board_detail::kTag, "could not retain the PSRAM reference clock: %s", esp_err_to_name(status));
            break;
        }
#endif
        // The task watchdog runs on a timer-group counter that keeps counting while the chip
        // sleeps, and its second stage resets the chip at twice the timeout. Left running, any
        // sleep longer than that comes back as a cold boot. IDF brackets the sleep with these
        // calls itself only for its esp_timer backend.
        const esp_err_t wdt_stopped = esp_task_wdt_stop();
        TakeRtcWatchdogBeforeSleep();
        StopInterruptWatchdog();
        const int64_t started_us = esp_timer_get_time();
        status = esp_light_sleep_start();
        WakeStep(4U);  // awake again
        StartInterruptWatchdog();
        ReleaseRtcWatchdogAfterSleep();
        restore_watchdog_armed = true;
        if (wdt_stopped == ESP_OK) {
            (void)esp_task_wdt_restart();
        }
#ifdef MICROPIXEL_CANDIS_RETAIN_PSRAM_CLOCK
        // Release this cycle's reference even if the PMU rejected sleep entry.
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_sleep_pd_config(ESP_PD_DOMAIN_XTAL, ESP_PD_OPTION_OFF));
#endif
        const uint64_t duration_ms = static_cast<uint64_t>(esp_timer_get_time() - started_us) / 1000U;
        // Kept where the next boot can read it too: a wake that does not survive its own
        // restore leaves no log line behind.
        gWakeTrace.causes = esp_sleep_get_wakeup_causes();
        gWakeTrace.slept_ms = duration_ms;
        if (status == ESP_OK) {
            ESP_LOGI(board_detail::kTag, "light sleep returned after %" PRIu64 " ms; wake causes 0x%08" PRIx32,
                     duration_ms, gWakeTrace.causes);
            break;
        }
        ESP_LOGW(board_detail::kTag, "light sleep entry rejected (attempt %" PRIu32 "): %s", attempt,
                 esp_err_to_name(status));
        if (status != ESP_ERR_SLEEP_REJECT || attempt == kSleepAttempts) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20U));
    }
    return status;
}

std::expected<void, device::PowerError> CandisBoard::SleepCycle() {
    // A quick second sleep request can arrive while the previous wake is still
    // bringing the Dock and CDC back. Finish that job before tearing them down.
    if (restore_submitted_) {
        (void)xSemaphoreTake(restore_done_, portMAX_DELAY);
        restore_submitted_ = false;
    }
    // The Host has dimmed the panel and suspended the App. Power down the
    // display, Dock, motor and USB until a PMU event wakes the display.
    esp_err_t status = esp_lv_adapter_pause(-1);
    if (status != ESP_OK) {
        ESP_LOGE(board_detail::kTag, "LVGL pause before sleep failed: %s", esp_err_to_name(status));
        return std::unexpected(device::PowerError::kDisplayPrepare);
    }

    power_key_.BeginSleepTransition();
    // The expansion monitor stops with its switch: the Dock is unpowered while the board
    // sleeps and is adopted again afterwards through the same path as at boot.
    // Order matters for the card. The monitor goes first so it cannot race the device
    // teardown; the devices come down next, which drains in-flight card traffic; only then
    // does the expansion rail follow. Stopping the rail first would be a powered card pull
    // in the middle of a write.
    dock_.StopMonitoring();
    dock_started_ = false;
    TakeDockDown();
    if (!card_drained_) {
        // One more bounded chance: a write that needs longer than the drain window is rare,
        // and the alternative is either corrupting the card or giving up the sleep.
        card_drained_ = state_.card.Release();
    }
    if (card_drained_) {
        dock_.Stop();
    } else {
        ESP_LOGE(board_detail::kTag, "card traffic did not drain; keeping the expansion rail up");
    }
    // A slow transfer keeps its card, slot and power until it completes.
    esp_err_t park_status = card_drained_ ? ESP_OK : ESP_ERR_TIMEOUT;
    if (park_status == ESP_OK && motor_ready_) {
        park_status = motor_.Suspend();
        if (park_status != ESP_OK) {
            park_status = motor_.Suspend();  // The same owner retries PWM and BLDO2 together.
        }
    }
    if (park_status != ESP_OK) {
        ESP_LOGE(board_detail::kTag, "peripherals could not quiesce: %s", esp_err_to_name(park_status));
        if (motor_ready_) {
            (void)motor_.Resume();
        }
        power_key_.FinishSleepTransition();
        const esp_err_t lvgl = esp_lv_adapter_resume();
        wake_reattach_ = true;
        StartDock();
        wake_reattach_ = false;
        return std::unexpected(lvgl == ESP_OK ? device::PowerError::kSleepRejected
                                              : device::PowerError::kDisplayRestore);
    }
    // Periodic PMU reads would wake the chip from light sleep; the battery job also
    // drains the power key line, so it comes back with the key poll after the sleep.
    battery_.StopMonitoring();
    // The Host has suspended the App by now, but the shared audio engine streams silence
    // for a 10 s grace period first, and a looping voice keeps the output up for good.
    // Only the amplifier enable is dropped here. The codec rail stays: the engine tracks
    // the codec as initialized and would not re-power it after a quick wake, so a rail
    // removed behind its back costs the next playback its sound. The engine's own idle
    // path still removes the rail once its grace period ends.
    if (codec_present_) {
        audio_output_.SilenceForSleep();
    }

    status = touch_input_.SetSleeping(true);
    if (status == ESP_OK) {
        status = display_pipeline_.Suspend();
    }
    if (status != ESP_OK) {
        ESP_LOGE(board_detail::kTag, "HMI sleep entry failed: %s", esp_err_to_name(status));
        const esp_err_t panel = display_pipeline_.Resume();
        const esp_err_t touch = touch_input_.SetSleeping(false);
        const esp_err_t lvgl = esp_lv_adapter_resume();
        power_key_.FinishSleepTransition();
        // The sleep was refused, so the App resumes right away with its audio session
        // intact: lift the mute the same way the wake path does.
        if (codec_present_) {
            audio_output_.RestoreAfterSleep();
        }
        // The Dock went down before the HMI refused to sleep: bring it back now, on this
        // task, for the same reason as on the wake path.
        if (motor_ready_) {
            (void)motor_.Resume();
        }
        if (!dock_started_) {
            wake_reattach_ = true;
            StartDock();
            wake_reattach_ = false;
        }
        RestorePeripheralsAfterSleep();
        if (panel != ESP_OK || touch != ESP_OK || lvgl != ESP_OK) {
            return std::unexpected(device::PowerError::kDisplayRestore);
        }
        return std::unexpected(device::PowerError::kDisplayShutdown);
    }

    gWakeTrace = {.magic = kWakeTraceMagic};
    WakeStep(1U);  // armed and about to sleep
    bool station_running = false;
    bool restore_watchdog_armed = false;
    esp_err_t sleep_status = GetStationRunning(station_running);
    if (sleep_status == ESP_OK) {
        gWakeTrace.connected_standby = station_running;
        ESP_LOGI(board_detail::kTag, "screen off: %s", station_running ? "connected standby" : "light sleep");
        sleep_status = candis::SuspendUsbCdcForSleep();
        if (sleep_status == ESP_OK) {
            WakeStep(2U);
            sleep_status = station_running ? WaitInConnectedStandby(restore_watchdog_armed)
                                          : WaitInLightSleep(restore_watchdog_armed);
        }
    } else {
        ESP_LOGE(board_detail::kTag, "cannot determine Wi-Fi station state: %s", esp_err_to_name(sleep_status));
    }
    WakeStep(5U);  // about to acknowledge the wake interrupt
    power_key_.FinishSleepTransition();
    WakeStep(6U);  // wake acknowledged

    // The panel comes first, so that the Host's wake fade has a surface to fade; the
    // brightness stays where the Host left it. USB and the Dock come back afterwards:
    // enumerating, loading the BMI270 configuration over I2C and mounting the card would
    // otherwise hold the screen dark for seconds after the key press.
    const int64_t awake_us = esp_timer_get_time();
    const esp_err_t panel = display_pipeline_.Resume();
    WakeStep(7U);  // panel back
    const int64_t panel_us = esp_timer_get_time();
    const esp_err_t touch = touch_input_.SetSleeping(false);
    const esp_err_t lvgl = esp_lv_adapter_resume();
    WakeStep(8U);  // LVGL back
    // Before the Host resumes the App: an output that was up before the sleep gets its
    // amplifier back, so the first sound after the wake is not silent.
    if (codec_present_) {
        audio_output_.RestoreAfterSleep();
    }
    // Wake latency is a user-visible property of this board: the panel has to be back
    // before the Host's fade can start, so how long that took is reported every cycle.
    ESP_LOGI(board_detail::kTag, "wake: panel on in %" PRId64 " ms, LVGL resumed in %" PRId64 " ms",
             (panel_us - awake_us) / 1000, (esp_timer_get_time() - panel_us) / 1000);
    // The HMI is back and LVGL runs again: the restore window the RTC watchdog was armed
    // for is over, and the Host's own watchdogs are in charge from here.
    if (restore_watchdog_armed) {
        FinishRtcWatchdogAfterWake();
    }
    // The Dock comes back before the Host resumes the App, synchronously. The App holds
    // sensor handles that the BMI270 answers; its Resume() restarts them at once, and with
    // the IMU not yet re-initialised Start() answers NOT_FOUND, the Guest resume fails and
    // the Host stops the App back to the Hall (seen with Tilt). Dock::Start() probes once
    // and reports an attached Dock before it returns, so the IMU and the card are up by
    // the time SleepCycle() returns. Only USB enumeration and the battery poll stay in the
    // background: nothing the App resumes depends on them.
    if (motor_ready_) {
        // Accept haptic requests again before resuming the App.
        const esp_err_t motor = motor_.Resume();
        if (motor != ESP_OK) {
            ESP_LOGW(board_detail::kTag, "motor worker did not return after the wake: %s", esp_err_to_name(motor));
        }
    }
    if (!dock_started_) {
        // Retry on every wake, not only when the previous cycle had a running monitor: a
        // StartDock() that failed once (rail, UART0, bus or task creation) used to disable
        // the Dock for the rest of the boot. Nothing was attached or removed while the
        // Dock had no power, so the re-adoption is not an arrival and does not pulse.
        wake_reattach_ = true;
        StartDock();
        wake_reattach_ = false;
    }
    WakeStep(9U);  // Dock restored
    restore_submitted_ = background_ != nullptr && background_->Submit(DeferredRestoreEntry, this);
    if (restore_submitted_) {
        ESP_LOGI(board_detail::kTag, "USB and battery resume in the background");
    } else {
        RestorePeripheralsAfterSleep();
    }
    if (panel != ESP_OK || touch != ESP_OK || lvgl != ESP_OK) {
        ESP_LOGE(board_detail::kTag, "HMI restore failed: panel=%s touch=%s lvgl=%s", esp_err_to_name(panel),
                 esp_err_to_name(touch), esp_err_to_name(lvgl));
        return std::unexpected(device::PowerError::kDisplayRestore);
    }
    if (sleep_status != ESP_OK) {
        return std::unexpected(device::PowerError::kSleepRejected);
    }
    ESP_LOGI(board_detail::kTag, "low-power cycle complete");
    return {};
}

void CandisBoard::DeferredRestoreEntry(void* context) {
    auto* board = static_cast<CandisBoard*>(context);
    board->RestorePeripheralsAfterSleep();
    xSemaphoreGive(board->restore_done_);
}

void CandisBoard::RestorePeripheralsAfterSleep() {
    // The Dock was already restored on the wake path itself (see SleepCycle): the App's
    // sensor handles need it before the Host resumes the App. What is left here is the
    // work no App depends on.
    WakeStep(9U);  // Dock restored (done before this was submitted)
    // The light sleep leaves the USB device attached but without an ACM function; the host
    // only gets its tty back once the stack is restarted. Runs here so the wake itself is
    // not delayed by enumeration.
    esp_err_t usb = candis::ReinitializeUsbCdcAfterSleep(state_.local_control);
    if (usb != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(50U));
        usb = candis::ReinitializeUsbCdcAfterSleep(state_.local_control);
    }
    WakeStep(10U);  // USB restored
    if (usb != ESP_OK) {
        ESP_LOGW(board_detail::kTag, "USB CDC did not restart after sleep: %s", esp_err_to_name(usb));
    }
    if (gWakeTrace.connected_standby) {
        ESP_LOGI(board_detail::kTag, "connected standby ended after %" PRIu64 " ms", gWakeTrace.slept_ms);
    }
    const esp_err_t status = battery_.StartMonitoring(candis::PowerKey::PollOnExecutor, &power_key_);
    WakeStep(11U);  // whole wake path done
    if (status != ESP_OK) {
        ESP_LOGE(board_detail::kTag, "battery monitoring did not resume after sleep: %s", esp_err_to_name(status));
    }
}

[[noreturn]] void CandisBoard::PowerOff() {
    for (;;) {
        const esp_err_t status = power_.RequestPowerOff();
        if (status == ESP_OK) {
            ESP_LOGI(board_detail::kTag, "PMU power-off requested");
            for (;;) {
                vTaskDelay(pdMS_TO_TICKS(1000U));
            }
        }
        ESP_LOGE(board_detail::kTag, "PMU power-off failed: %s", esp_err_to_name(status));
        vTaskDelay(pdMS_TO_TICKS(200U));
    }
}

}  // namespace

Board& ConfiguredBoard() {
    static CandisBoard board;
    return board;
}

}  // namespace micropixel::platform
