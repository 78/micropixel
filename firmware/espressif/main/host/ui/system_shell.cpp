#include "host/ui/system_shell.hpp"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace micropixel::host_ui {
namespace {

constexpr char kTag[] = "micropixel_shell";
constexpr uint32_t kMillisecondsPerMinute = 60U * 1000U;

}  // namespace

SystemShell::SystemShell(SystemUi& ui) : ui_(ui) {
    action_queue_ = xQueueCreateStatic(kActionQueueCapacity, sizeof(SystemUiAction), action_queue_bytes_.data(),
                                       &action_queue_storage_);
    RecordUserActivity();
}

SystemShell::~SystemShell() {
    ui_.StopWatchingGuestActions(this);
#if CONFIG_MICROPIXEL_POWER_KEY_MENU
    ui_.DismissPowerMenu();
#endif
    ui_.LeaveStatusLayer(0U);
    ui_.LeaveWifiSettings();
    ui_.LeaveAppManagement();
    ui_.LeaveRemoteControl();
    ui_.LeaveSystemInformation();
    ui_.LeavePowerManagement();
    ui_.LeaveSystemMenu();
    ui_.LeaveHall();
}

std::expected<void, SystemUiError> SystemShell::ShowHall(const HallModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowHall(model, ReceiveAction, this);
}

void SystemShell::UpdateHallStatusBar(const HallStatusBarModel& model) { ui_.UpdateHallStatusBar(model); }

void SystemShell::UpdateHallInstallProgress(uint32_t app_index, uint8_t progress_percent) {
    ui_.UpdateHallInstallProgress(app_index, progress_percent);
}

std::optional<SystemUiAction> SystemShell::PollAction(TickType_t timeout) {
    TickType_t receive_timeout = AutoSleepAwareTimeout(timeout);
    for (;;) {
        {
            std::lock_guard lock(network_switch_action_mutex_);
            if (network_switch_action_overflow_) {
                const auto action = *network_switch_action_overflow_;
                network_switch_action_overflow_.reset();
                return action;
            }
        }
        if (action_sheet_pending_.exchange(false, std::memory_order_acq_rel)) {
            ui_.PresentPendingActionSheet();
        }
        SystemUiAction action{};
        if (action_queue_ == nullptr || xQueueReceive(action_queue_, &action, receive_timeout) != pdTRUE) {
            if (RequestAutoSleepIfDue()) {
                receive_timeout = 0U;
                continue;
            }
            return std::nullopt;
        }
        if (action.type == SystemUiActionType::kPowerButtonPressed) {
            power_button_queued_.store(false, std::memory_order_release);
            if (!power_button_pending_.load(std::memory_order_acquire)) {
                receive_timeout = 0U;
                continue;
            }
            action.timestamp_us = power_button_timestamp_us_.load(std::memory_order_acquire);
#if CONFIG_MICROPIXEL_POWER_KEY_MENU
        } else if (action.type == SystemUiActionType::kPowerLongPress) {
            power_long_press_queued_.store(false, std::memory_order_release);
            if (!power_long_press_pending_.load(std::memory_order_acquire)) {
                receive_timeout = 0U;
                continue;
            }
            action.timestamp_us = power_long_press_timestamp_us_.load(std::memory_order_acquire);
#endif
        } else if (action.type == SystemUiActionType::kPowerOffRequested) {
            power_off_queued_.store(false, std::memory_order_release);
            if (!power_off_pending_.load(std::memory_order_acquire)) {
                receive_timeout = 0U;
                continue;
            }
            action.timestamp_us = power_off_timestamp_us_.load(std::memory_order_acquire);
        } else if (action.type == SystemUiActionType::kNetworkStateChanged) {
            wifi_state_change_pending_.store(false, std::memory_order_release);
            wifi_state_change_queued_.store(false, std::memory_order_release);
        } else if (action.type == SystemUiActionType::kBatteryStateChanged) {
            battery_state_change_pending_.store(false, std::memory_order_release);
            battery_state_change_queued_.store(false, std::memory_order_release);
            RefreshExternalPowerState();
        } else if (action.type == SystemUiActionType::kTimeStateChanged) {
            time_state_change_pending_.store(false, std::memory_order_release);
            time_state_change_queued_.store(false, std::memory_order_release);
        } else if (action.type == SystemUiActionType::kRemoteCommandReady) {
            remote_command_pending_.store(false, std::memory_order_release);
            remote_command_queued_.store(false, std::memory_order_release);
        } else if (action.type == SystemUiActionType::kUserActivity) {
            user_activity_pending_.store(false, std::memory_order_release);
            user_activity_queued_.store(false, std::memory_order_release);
        }
        QueuePendingWifiStateChange();
        QueuePendingBatteryStateChange();
        QueuePendingTimeStateChange();
        QueuePendingRemoteCommand();
        QueuePendingUserActivity();
        if (action.type != SystemUiActionType::kPowerButtonPressed) {
            QueuePendingPowerButton();
        }
#if CONFIG_MICROPIXEL_POWER_KEY_MENU
        if (action.type != SystemUiActionType::kPowerLongPress) {
            QueuePendingPowerLongPress();
        }
#endif
        if (action.type != SystemUiActionType::kPowerOffRequested) {
            QueuePendingPowerOff();
        }
        if (action.type == SystemUiActionType::kPresentActionSheet) {
            if (action_sheet_pending_.exchange(false, std::memory_order_acq_rel)) {
                ui_.PresentPendingActionSheet();
            }
            return std::nullopt;
        }
        if (action.type == SystemUiActionType::kRemoteCommandReady ||
            action.type == SystemUiActionType::kUserActivity) {
            return std::nullopt;
        }
        return action;
    }
}

void SystemShell::LeaveHall() { ui_.LeaveHall(); }

void SystemShell::PauseHallCoverLoading() { ui_.PauseHallCoverLoading(); }

void SystemShell::ResumeHallCoverLoading() { ui_.ResumeHallCoverLoading(); }

void SystemShell::PrepareAppLaunch(uint32_t app_index) { ui_.PrepareAppLaunch(app_index); }

std::expected<void, SystemUiError> SystemShell::RestoreGuestView() { return ui_.RestoreGuestView(); }

void SystemShell::WatchGuestActions() {
    if (action_queue_ == nullptr) {
        return;
    }
    ResetActionQueue();
    ui_.WatchGuestActions(ReceiveAction, this);
}

void SystemShell::StopWatchingGuestActions() { ui_.StopWatchingGuestActions(this); }

std::expected<HallCoverModel, SystemUiError> SystemShell::CaptureGuestFrame(uint32_t hall_app_index,
                                                                            uint64_t trigger_timestamp_us) {
    return ui_.CaptureGuestFrame(hall_app_index, trigger_timestamp_us);
}

std::expected<ScreenCapture, SystemUiError> SystemShell::CaptureScreenJpeg() { return ui_.CaptureScreenJpeg(); }

bool SystemShell::SupportsScreenCapture() const { return ui_.SupportsScreenCapture(); }

void SystemShell::ReleaseGuestSnapshot() { ui_.ReleaseGuestSnapshot(); }

std::expected<void, SystemUiError> SystemShell::ShowSystemMenu(const SystemMenuModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowSystemMenu(model, ReceiveAction, this);
}

void SystemShell::UpdateSystemMenu(const SystemMenuModel& model) { ui_.UpdateSystemMenu(model); }

void SystemShell::LeaveSystemMenu() { ui_.LeaveSystemMenu(); }

void SystemShell::ApplyTheme(SystemThemeMode mode) { ui_.ApplyTheme(mode); }

std::expected<void, SystemUiError> SystemShell::ShowSystemInformation(const SystemInformationModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowSystemInformation(model, ReceiveAction, this);
}

void SystemShell::UpdateSystemInformation(const SystemInformationModel& model) { ui_.UpdateSystemInformation(model); }

void SystemShell::LeaveSystemInformation() { ui_.LeaveSystemInformation(); }

std::expected<void, SystemUiError> SystemShell::ShowPowerManagement(const PowerManagementModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowPowerManagement(model, ReceiveAction, this);
}

void SystemShell::UpdatePowerManagement(const PowerManagementModel& model) { ui_.UpdatePowerManagement(model); }

void SystemShell::LeavePowerManagement() { ui_.LeavePowerManagement(); }

std::expected<void, SystemUiError> SystemShell::ShowAppearance(const AppearanceModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowAppearance(model, ReceiveAction, this);
}

void SystemShell::UpdateAppearance(const AppearanceModel& model) { ui_.UpdateAppearance(model); }

void SystemShell::LeaveAppearance() { ui_.LeaveAppearance(); }

std::expected<void, SystemUiError> SystemShell::ShowRemoteControl(const RemoteControlModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowRemoteControl(model, ReceiveAction, this);
}

void SystemShell::UpdateRemoteControl(const RemoteControlModel& model) { ui_.UpdateRemoteControl(model); }

void SystemShell::LeaveRemoteControl() { ui_.LeaveRemoteControl(); }

std::expected<void, SystemUiError> SystemShell::ShowAppManagement(const AppManagementModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowAppManagement(model, ReceiveAction, this);
}

void SystemShell::LeaveAppManagement() { ui_.LeaveAppManagement(); }

std::expected<void, SystemUiError> SystemShell::ShowWifiSettings(const WifiSettingsModel& model) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowWifiSettings(model, ReceiveAction, this);
}

void SystemShell::UpdateWifiSettings(const WifiSettingsModel& model) { ui_.UpdateWifiSettings(model); }

void SystemShell::LeaveWifiSettings() { ui_.LeaveWifiSettings(); }

std::expected<void, SystemUiError> SystemShell::ShowStatusLayer(const StatusLayerModel& model,
                                                                uint64_t trigger_timestamp_us) {
    if (action_queue_ == nullptr) {
        return std::unexpected(SystemUiError::kUnavailable);
    }
    ResetActionQueue();
    return ui_.ShowStatusLayer(model, trigger_timestamp_us, ReceiveAction, this);
}

void SystemShell::UpdateStatusLayer(const StatusLayerModel& model) { ui_.UpdateStatusLayer(model); }

void SystemShell::LeaveStatusLayer(uint64_t trigger_timestamp_us) { ui_.LeaveStatusLayer(trigger_timestamp_us); }

void SystemShell::UpdatePerformanceOverlay(bool enabled, const CpuUsageSample& cpu) {
    ui_.UpdatePerformanceOverlay(enabled, cpu);
}

void SystemShell::ApplyBrightness(uint8_t percent) { ui_.ApplyBrightness(percent); }

void SystemShell::ApplyVolume(uint8_t percent) { ui_.ApplyVolume(percent); }

std::expected<void, SystemUiError> SystemShell::ShowShutdown() {
    ui_.StopWatchingGuestActions(this);
    return ui_.ShowShutdown();
}

std::expected<void, SystemUiError> SystemShell::ShowPowerMenu() { return ui_.ShowPowerMenu(ReceiveAction, this); }

void SystemShell::DismissPowerMenu() { ui_.DismissPowerMenu(); }

#if CONFIG_MICROPIXEL_POWER_KEY_MENU
bool SystemShell::NotifyPowerLongPress(uint64_t timestamp_us) {
    if (action_queue_ == nullptr) {
        return false;
    }
    // A hold is not a click: it takes no part in the flag that keeps one power request
    // at a time, because the menu it opens is closed by the next click.
    power_long_press_timestamp_us_.store(timestamp_us, std::memory_order_release);
    power_long_press_pending_.store(true, std::memory_order_release);
    QueuePendingPowerLongPress();
    return true;
}

bool SystemShell::ConsumePowerLongPress() {
    const bool pending = power_long_press_pending_.exchange(false, std::memory_order_acq_rel);
    power_long_press_queued_.store(false, std::memory_order_release);
    return pending;
}
#endif

bool SystemShell::NotifyPowerButtonPressed(uint64_t timestamp_us) {
    if (action_queue_ == nullptr) {
        return false;
    }
    bool expected = false;
    if (!power_transition_pending_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return false;
    }
    power_button_timestamp_us_.store(timestamp_us, std::memory_order_release);
    power_button_pending_.store(true, std::memory_order_release);
    QueuePendingPowerButton();
    return true;
}

bool SystemShell::NotifyPowerOffRequested(uint64_t timestamp_us) {
    if (action_queue_ == nullptr) {
        return false;
    }
    bool expected = false;
    if (!power_transition_pending_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return false;
    }
    power_off_timestamp_us_.store(timestamp_us, std::memory_order_release);
    power_off_pending_.store(true, std::memory_order_release);
    QueuePendingPowerOff();
    return true;
}

bool SystemShell::PowerOffRequested() const { return power_off_pending_.load(std::memory_order_acquire); }

bool SystemShell::ConsumePowerOffRequested() {
    const bool pending = power_off_pending_.exchange(false, std::memory_order_acq_rel);
    power_off_queued_.store(false, std::memory_order_release);
    if (pending) {
        power_transition_pending_.store(false, std::memory_order_release);
    }
    QueuePendingPowerOff();
    return pending;
}

bool SystemShell::PowerTransitionRequested() const {
    return power_transition_pending_.load(std::memory_order_acquire) || PowerLongPressPending();
}

bool SystemShell::PowerButtonPressed() const { return power_button_pending_.load(std::memory_order_acquire); }

bool SystemShell::ConsumePowerButtonPressed() {
    const bool pending = power_button_pending_.exchange(false, std::memory_order_acq_rel);
    power_button_queued_.store(false, std::memory_order_release);
    if (pending) {
        power_transition_pending_.store(false, std::memory_order_release);
    }
    QueuePendingPowerButton();
    return pending;
}

void SystemShell::NotifyNetworkStateChanged() {
    if (action_queue_ == nullptr) {
        return;
    }
    wifi_state_change_pending_.store(true, std::memory_order_release);
    QueuePendingWifiStateChange();
}

void SystemShell::NotifyBatteryStateChanged() {
    if (action_queue_ == nullptr) {
        return;
    }
    battery_state_change_pending_.store(true, std::memory_order_release);
    QueuePendingBatteryStateChange();
}

void SystemShell::NotifyTimeStateChanged() {
    if (action_queue_ == nullptr) {
        return;
    }
    time_state_change_pending_.store(true, std::memory_order_release);
    QueuePendingTimeStateChange();
}

void SystemShell::NotifyRemoteCommandReady() {
    if (action_queue_ == nullptr) {
        return;
    }
    remote_command_pending_.store(true, std::memory_order_release);
    QueuePendingRemoteCommand();
}

uint32_t SystemShell::UserIdleMs() const {
    return static_cast<uint32_t>((xTaskGetTickCount() - last_user_activity_ticks_.load(std::memory_order_acquire)) *
                                 portTICK_PERIOD_MS);
}

void SystemShell::NotifyUserActivity() {
    if (action_queue_ == nullptr) {
        return;
    }
    RecordUserActivity();
    user_activity_pending_.store(true, std::memory_order_release);
    QueuePendingUserActivity();
}

void SystemShell::ConfigureAutoSleep(uint8_t timeout_minutes, ExternalPowerStateQuery power_query, void* power_context,
                                     device::IdlePowerAction action) {
    idle_power_action_ = action;
    external_power_query_ = power_query;
    external_power_context_ = power_context;
    SetAutoSleepTimeout(timeout_minutes);
    RefreshExternalPowerState();
}

void SystemShell::SetAutoSleepTimeout(uint8_t timeout_minutes) {
    auto_sleep_timeout_minutes_.store(idle_power_action_ == device::IdlePowerAction::kDisabled ? 0U : timeout_minutes,
                                      std::memory_order_release);
    RecordUserActivity();
}

void SystemShell::NotifyPowerCycleCompleted() { RecordUserActivity(); }

void SystemShell::QueuePendingPowerButton() {
    if (action_queue_ == nullptr || !power_button_pending_.load(std::memory_order_acquire) ||
        power_button_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{
        .type = SystemUiActionType::kPowerButtonPressed,
        .timestamp_us = power_button_timestamp_us_.load(std::memory_order_acquire),
    };
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        power_button_queued_.store(false, std::memory_order_release);
    }
}

#if CONFIG_MICROPIXEL_POWER_KEY_MENU
void SystemShell::QueuePendingPowerLongPress() {
    if (action_queue_ == nullptr || !power_long_press_pending_.load(std::memory_order_acquire) ||
        power_long_press_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{
        .type = SystemUiActionType::kPowerLongPress,
        .timestamp_us = power_long_press_timestamp_us_.load(std::memory_order_acquire),
    };
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        power_long_press_queued_.store(false, std::memory_order_release);
    }
}
#endif

void SystemShell::QueuePendingPowerOff() {
    if (action_queue_ == nullptr || !power_off_pending_.load(std::memory_order_acquire) ||
        power_off_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{
        .type = SystemUiActionType::kPowerOffRequested,
        .timestamp_us = power_off_timestamp_us_.load(std::memory_order_acquire),
    };
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        power_off_queued_.store(false, std::memory_order_release);
    }
}

void SystemShell::QueuePendingWifiStateChange() {
    if (action_queue_ == nullptr || !wifi_state_change_pending_.load(std::memory_order_acquire) ||
        wifi_state_change_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{.type = SystemUiActionType::kNetworkStateChanged};
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        wifi_state_change_queued_.store(false, std::memory_order_release);
    }
}

void SystemShell::QueuePendingBatteryStateChange() {
    if (action_queue_ == nullptr || !battery_state_change_pending_.load(std::memory_order_acquire) ||
        battery_state_change_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{.type = SystemUiActionType::kBatteryStateChanged};
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        battery_state_change_queued_.store(false, std::memory_order_release);
    }
}

void SystemShell::QueuePendingTimeStateChange() {
    if (action_queue_ == nullptr || !time_state_change_pending_.load(std::memory_order_acquire) ||
        time_state_change_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{.type = SystemUiActionType::kTimeStateChanged};
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        time_state_change_queued_.store(false, std::memory_order_release);
    }
}

void SystemShell::QueuePendingRemoteCommand() {
    if (action_queue_ == nullptr || !remote_command_pending_.load(std::memory_order_acquire) ||
        remote_command_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{.type = SystemUiActionType::kRemoteCommandReady};
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        remote_command_queued_.store(false, std::memory_order_release);
    }
}

void SystemShell::QueuePendingUserActivity() {
    if (action_queue_ == nullptr || !user_activity_pending_.load(std::memory_order_acquire) ||
        user_activity_queued_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const SystemUiAction action{.type = SystemUiActionType::kUserActivity};
    if (xQueueSend(action_queue_, &action, 0U) != pdTRUE) {
        user_activity_queued_.store(false, std::memory_order_release);
    }
}

void SystemShell::RefreshExternalPowerState() {
    bool connected = false;
    const bool available =
        external_power_query_ != nullptr && external_power_query_(external_power_context_, connected);
    const bool began_running_on_battery =
        available && !connected && (!external_power_available_ || external_power_connected_);
    external_power_available_ = available;
    external_power_connected_ = connected;
    if (began_running_on_battery) {
        RecordUserActivity();
    }
}

TickType_t SystemShell::AutoSleepAwareTimeout(TickType_t requested_timeout) const {
    const uint8_t timeout_minutes = auto_sleep_timeout_minutes_.load(std::memory_order_acquire);
    if (timeout_minutes == 0U || !external_power_available_ || external_power_connected_) {
        return requested_timeout;
    }
    const TickType_t timeout_ticks = pdMS_TO_TICKS(static_cast<uint32_t>(timeout_minutes) * kMillisecondsPerMinute);
    const TickType_t elapsed_ticks = xTaskGetTickCount() - last_user_activity_ticks_.load(std::memory_order_acquire);
    if (elapsed_ticks >= timeout_ticks) {
        return 0U;
    }
    const TickType_t remaining_ticks = timeout_ticks - elapsed_ticks;
    return requested_timeout < remaining_ticks ? requested_timeout : remaining_ticks;
}

bool SystemShell::RequestAutoSleepIfDue() {
    const uint8_t timeout_minutes = auto_sleep_timeout_minutes_.load(std::memory_order_acquire);
    if (timeout_minutes == 0U || !external_power_available_ || external_power_connected_) {
        return false;
    }
    const TickType_t timeout_ticks = pdMS_TO_TICKS(static_cast<uint32_t>(timeout_minutes) * kMillisecondsPerMinute);
    const TickType_t now_ticks = xTaskGetTickCount();
    const TickType_t elapsed_ticks = now_ticks - last_user_activity_ticks_.load(std::memory_order_acquire);
    if (elapsed_ticks < timeout_ticks) {
        return false;
    }
    const uint64_t timestamp_us = static_cast<uint64_t>(now_ticks) * portTICK_PERIOD_MS * 1000U;
    const bool power_off = idle_power_action_ == device::IdlePowerAction::kPowerOff;
    const bool accepted = power_off ? NotifyPowerOffRequested(timestamp_us) : NotifyPowerButtonPressed(timestamp_us);
    if (accepted) {
        ESP_LOGI(kTag, "auto %s requested after %u minutes without interaction", power_off ? "power off" : "sleep",
                 static_cast<unsigned>(timeout_minutes));
    }
    return PowerTransitionRequested();
}

void SystemShell::RecordUserActivity() {
    last_user_activity_ticks_.store(xTaskGetTickCount(), std::memory_order_release);
}

void SystemShell::ResetActionQueue() {
    if (action_queue_ == nullptr) {
        return;
    }
    (void)xQueueReset(action_queue_);
    {
        std::lock_guard lock(network_switch_action_mutex_);
        network_switch_action_overflow_.reset();
    }
    power_button_queued_.store(false, std::memory_order_release);
#if CONFIG_MICROPIXEL_POWER_KEY_MENU
    power_long_press_queued_.store(false, std::memory_order_release);
#endif
    power_off_queued_.store(false, std::memory_order_release);
    wifi_state_change_queued_.store(false, std::memory_order_release);
    battery_state_change_queued_.store(false, std::memory_order_release);
    time_state_change_queued_.store(false, std::memory_order_release);
    remote_command_queued_.store(false, std::memory_order_release);
    user_activity_queued_.store(false, std::memory_order_release);
    QueuePendingPowerButton();
#if CONFIG_MICROPIXEL_POWER_KEY_MENU
    QueuePendingPowerLongPress();
#endif
    QueuePendingPowerOff();
    QueuePendingWifiStateChange();
    QueuePendingBatteryStateChange();
    QueuePendingTimeStateChange();
    QueuePendingRemoteCommand();
    QueuePendingUserActivity();
}

void SystemShell::ReceiveAction(void* context, const SystemUiAction& action) {
    auto* shell = static_cast<SystemShell*>(context);
    if (shell != nullptr && shell->action_queue_ != nullptr) {
        if (action.type == SystemUiActionType::kPresentActionSheet &&
            shell->action_sheet_pending_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (xQueueSend(shell->action_queue_, &action, 0U) != pdTRUE) {
            if (action.type == SystemUiActionType::kSetCellularEnabled ||
                action.type == SystemUiActionType::kSetWifiEnabled) {
                std::lock_guard lock(shell->network_switch_action_mutex_);
                shell->network_switch_action_overflow_ = action;
                return;
            }
            ESP_LOGW(kTag, "System action queue full; dropped action=%u", static_cast<unsigned>(action.type));
        }
    }
}

}  // namespace micropixel::host_ui
