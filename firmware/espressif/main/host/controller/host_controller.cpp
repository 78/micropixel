#include "host/controller/host_controller.hpp"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string_view>
#include <utility>

#include "device/contracts/battery.hpp"
#include "device/contracts/cellular.hpp"
#include "device/contracts/power.hpp"
#include "device/contracts/wifi.hpp"
#include "device/device_services.hpp"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "host/controller/app_controller.hpp"
#include "host/controller/control_dispatcher.hpp"
#include "host/controller/hall_battery_policy.hpp"
#include "host/controller/host_power_coordinator.hpp"
#include "host/controller/remote/remote_control_agent.hpp"
#include "host/fonts/language_packs.hpp"
#include "host/logging/system_log_buffer.hpp"
#include "host/time/system_time.hpp"
#include "host/ui/app_management_model.hpp"
#include "host/ui/hall_install_model.hpp"
#include "host/ui/system_settings_store.hpp"
#include "host/ui/system_shell.hpp"
#include "platform/memory/ext_ram_bss.hpp"
#include "runtime/app_runtime.hpp"
#include "runtime/bundle/app_environment.hpp"
#include "runtime/bundle/app_store.hpp"
#include "runtime/services/app_storage.hpp"
#include "runtime/wamr/diagnostics.h"
#include "sdkconfig.h"
#include "work/background_executor.hpp"
#include "work/task_policy.hpp"

namespace micropixel::firmware {
namespace {

constexpr char kTag[] = "micropixel_host";
constexpr TickType_t kCooperativeStopTimeout = pdMS_TO_TICKS(CONFIG_WAMR_DEFAULT_WATCHDOG_TIMEOUT_MS);
constexpr TickType_t kForcedStopTimeout = pdMS_TO_TICKS(2500);
constexpr int64_t kPerformanceSamplePeriodUs = 1000LL * 1000LL;
constexpr int64_t kBatterySamplePeriodUs = 1000000;
constexpr int64_t kHallStatusSamplePeriodUs = 5LL * 1000LL * 1000LL;
constexpr int64_t kWifiScanRefreshDelayUs = 10LL * 1000LL * 1000LL;
constexpr int64_t kWifiScanRetryDelayUs = 1000LL * 1000LL;
constexpr TickType_t kPowerSuspendTimeout = pdMS_TO_TICKS(500U);
constexpr TickType_t kShutdownRemoteStopTimeout = pdMS_TO_TICKS(500U);
constexpr std::array<std::string_view, 5U> kBuiltinLocales{"en", "zh-CN", "zh-TW", "ja-JP", "ko-KR"};

template <typename T>
struct HeapCapsObjectDeleter final {
    void operator()(T* value) const {
        if (value != nullptr) {
            value->~T();
            heap_caps_free(value);
        }
    }
};

template <typename T>
using HeapCapsObjectPtr = std::unique_ptr<T, HeapCapsObjectDeleter<T>>;

template <typename T, typename... Args>
HeapCapsObjectPtr<T> MakePsramObject(Args&&... args) {
    void* memory = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == nullptr) {
        memory = heap_caps_malloc(sizeof(T), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (memory == nullptr) {
        return {};
    }
    return HeapCapsObjectPtr<T>(new (memory) T(std::forward<Args>(args)...));
}

class CpuUsageSampler final {
   public:
    void Reset() {
        last_sample_us_ = 0U;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        last_idle_time_ = {};
#endif
    }

    // Returns the load since the previous call: aggregate over all cores plus a
    // per-core split when the kernel exposes per-core idle counters. The split
    // is what tells whether the Guest core or the system core is saturated.
    [[nodiscard]] host_ui::CpuUsageSample Sample() {
        host_ui::CpuUsageSample sample{};
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        using Counter = configRUN_TIME_COUNTER_TYPE;
        constexpr size_t kCores = static_cast<size_t>(configNUMBER_OF_CORES);
        static_assert(kCores <= host_ui::CpuUsageSample::kMaxCores);
        std::array<Counter, host_ui::CpuUsageSample::kMaxCores> idle_time{};
        bool per_core = false;
#if defined(CONFIG_FREERTOS_SMP) && CONFIG_FREERTOS_SMP
        idle_time[0] = ulTaskGetIdleRunTimeCounter();
#else
        per_core = true;
        for (size_t core = 0; core < kCores; ++core) {
            idle_time[core] = ulTaskGetIdleRunTimeCounterForCore(static_cast<BaseType_t>(core));
        }
#endif
        const uint64_t now_us = static_cast<uint64_t>(esp_timer_get_time());
        if (last_sample_us_ == 0U) {
            last_sample_us_ = now_us;
            last_idle_time_ = idle_time;
            return sample;
        }
        const uint64_t elapsed_us = now_us - last_sample_us_;
        last_sample_us_ = now_us;
        if (elapsed_us == 0U) {
            last_idle_time_ = idle_time;
            return sample;
        }
        uint64_t idle_total = 0U;
        for (size_t core = 0; core < kCores; ++core) {
            const Counter previous = last_idle_time_[core];
            const Counter current = idle_time[core];
            const Counter delta = current >= previous ? current - previous
                                                      : std::numeric_limits<Counter>::max() - previous + current + 1U;
            idle_total += delta;
            if (per_core) {
                const uint64_t idle_percent = static_cast<uint64_t>(delta) * 100U / elapsed_us;
                sample.per_core_percent[core] = static_cast<uint8_t>(idle_percent < 100U ? 100U - idle_percent : 0U);
            }
        }
        last_idle_time_ = idle_time;
        const uint64_t idle_percent = idle_total * 100U / (elapsed_us * kCores);
        sample.total_percent = static_cast<uint8_t>(idle_percent < 100U ? 100U - idle_percent : 0U);
        sample.core_count = per_core ? static_cast<uint8_t>(kCores) : 0U;
#endif
        return sample;
    }

   private:
    uint64_t last_sample_us_{};
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    std::array<configRUN_TIME_COUNTER_TYPE, host_ui::CpuUsageSample::kMaxCores> last_idle_time_{};
#endif
};

bool ReadHallCover(const void* context, host_ui::HallCoverConsumer consume, void* consumer_context) {
    const auto& app = *static_cast<const runtime::InstalledApp*>(context);
    auto mapping = runtime::LaunchAssetMapping::Open(app.source);
    if (!mapping) {
        ESP_LOGW(kTag, "App Hall cover unavailable: app=%s", app.app_id.data());
        return false;
    }
    const auto& asset = mapping->asset();
    const host_ui::HallCoverModel source{
        .data = asset.data,
        .size = asset.size,
        .width = asset.width,
        .height = asset.height,
        .stride = asset.stride,
        .format = asset.format == MICROPIXEL_BUNDLE_FORMAT_JPEG
                      ? host_ui::HallCoverFormat::kJpeg
                      : (asset.format == MICROPIXEL_BUNDLE_FORMAT_PNG ? host_ui::HallCoverFormat::kPng
                                                                      : host_ui::HallCoverFormat::kRgb888)};
    return consume(consumer_context, source);
}

uint64_t HallCoverKey(const runtime::InstalledApp& app) {
    // The catalog already owns the Bundle digest. No asset read is needed to
    // identify a cached cover; replacing the Bundle invalidates its thumbnail.
    uint64_t key = 14695981039346656037ULL;
    for (const uint8_t byte : app.sha256) {
        key = (key ^ byte) * 1099511628211ULL;
    }
    return key != 0U ? key : 1U;
}

host_ui::HallBatteryModel MakeHallBatteryModel(const device::BatterySnapshot& battery) {
    const bool charging =
        hall_battery_policy::ShowCharging(battery.charging_available, battery.charging,
                                          battery.external_power_available, battery.external_power_connected);
    return {.percent = battery.percent, .available = battery.available, .charging = charging};
}

host_ui::HallStatusBarModel MakeHallStatusBarModel(host::network::Network& network,
                                                   const device::BatterySnapshot& battery) {
    // Only the Host UI task builds these models; keep the copied route off its stack.
    static MICROPIXEL_EXT_RAM_BSS host::network::NetworkSnapshot snapshot;
    network.CopySnapshot(snapshot);
    const auto& wifi = snapshot.wifi;
    const auto& cellular = snapshot.cellular;
    return {.time_text = system_time::FormatBeijingClock(std::time(nullptr)),
            .wifi = {.ssid = wifi.ssid,
                     .rssi = wifi.rssi,
                     .available = wifi.available,
                     .enabled = wifi.enabled,
                     .connected = wifi.connected},
            .cellular = {.signal_bars = cellular.signal_bars,
                         .available = cellular.available,
                         .enabled = cellular.enabled,
                         .connected = cellular.connected},
            .battery = MakeHallBatteryModel(battery)};
}

void FillHallModel(host_ui::HallModel& model, const runtime::InstalledAppCatalog& catalog,
                   host::network::Network& network, const device::BatterySnapshot& battery, host_ui::HallStatus status,
                   const runtime::AppRunOutcome* outcome = nullptr, uint32_t detail = 0U, bool launch_enabled = true,
                   const std::optional<uint32_t>& suspended_index = std::nullopt,
                   const host_ui::HallCoverModel* suspended_snapshot = nullptr, uint64_t transition_trigger_us = 0U,
                   bool firmware_update_available = false, const control::InstallActivity* install_activity = nullptr) {
    const bool install_active = install_activity != nullptr && install_activity->active;
    // Reset reused entries, including covers and running/installing flags.
    for (auto& app : model.apps) {
        app = {};
    }
    model.app_count = std::min(catalog.count, host_ui::kMaxHallApps);
    model.status_app_id = outcome != nullptr ? outcome->app_id.data() : nullptr;
    model.status_error_phase = outcome != nullptr && status == host_ui::HallStatus::kAppFailed
                                   ? runtime::AppSessionErrorPhase(outcome->error)
                                   : nullptr;
    model.status_error_code = outcome != nullptr && status == host_ui::HallStatus::kAppFailed
                                  ? runtime::AppSessionErrorCode(outcome->error)
                                  : nullptr;
    model.status_error_detail =
        outcome != nullptr && status == host_ui::HallStatus::kAppFailed ? outcome->detail.data() : nullptr;
    model.status = status;
    model.detail = detail;
    model.status_exit_code = outcome != nullptr ? outcome->exit_code : 0;
    model.status_has_exit_code = outcome != nullptr && outcome->has_exit_code;
    model.launch_enabled = launch_enabled && !install_active;
    model.status_bar = MakeHallStatusBarModel(network, battery);
    model.transition_trigger_us = transition_trigger_us;
    model.firmware_update_available = firmware_update_available;
    model.install_active = install_active;
    for (uint32_t index = 0U; index < catalog.count && index < host_ui::kMaxHallApps; ++index) {
        model.apps[index].app_id = catalog.apps[index].app_id.data();
        model.apps[index].display_name = catalog.apps[index].display_name.data();
        model.apps[index].cover = {.cache_key = HallCoverKey(catalog.apps[index]),
                                   .reader_context = &catalog.apps[index],
                                   .read_source = ReadHallCover};
        if (suspended_index.has_value() && *suspended_index == index) {
            model.apps[index].running = true;
            if (suspended_snapshot != nullptr && suspended_snapshot->data != nullptr) {
                model.apps[index].cover = *suspended_snapshot;
            }
        }
    }
    if (install_active) {
        host_ui::ApplyHallInstallation(model, install_activity->app_id.data(), install_activity->progress_percent);
    }
    model.install_missing_bytes = 0U;
    if (install_activity != nullptr && !install_active && install_activity->error[0] != '\0') {
        model.status = host_ui::HallStatus::kAppFailed;
        model.status_app_id = install_activity->app_id.data();
        model.status_error_phase = "install";
        model.status_error_code = install_activity->error.data();
        model.status_error_detail = nullptr;
        model.status_has_exit_code = false;
        model.install_missing_bytes = install_activity->required_bytes > install_activity->free_bytes
                                          ? install_activity->required_bytes - install_activity->free_bytes
                                          : 0U;
    }
}

std::expected<runtime::AppRunOutcome, AppControllerError> StopApp(AppController& controller) {
    return controller.Stop(kCooperativeStopTimeout, kForcedStopTimeout);
}

bool ShowHall(host_ui::SystemShell& shell, const host_ui::HallModel& model) {
    auto result = shell.ShowHall(model);
    if (!result) {
        ESP_LOGE(kTag, "failed to render App Hall: error=%u", static_cast<unsigned>(result.error()));
        return false;
    }
    return true;
}

bool RefreshBatteryStatus(host_ui::StatusLayerModel& model, device::Battery& battery) {
    const device::BatterySnapshot snapshot = battery.Snapshot();
    const bool changed = model.battery_percent != snapshot.percent || model.battery_available != snapshot.available ||
                         model.battery_charging != snapshot.charging ||
                         model.battery_discharging != snapshot.discharging ||
                         model.battery_charging_available != snapshot.charging_available ||
                         model.external_power_connected != snapshot.external_power_connected ||
                         model.external_power_available != snapshot.external_power_available;
    model.battery_percent = snapshot.percent;
    model.battery_available = snapshot.available;
    model.battery_charging = snapshot.charging;
    model.battery_discharging = snapshot.discharging;
    model.battery_charging_available = snapshot.charging_available;
    model.external_power_connected = snapshot.external_power_connected;
    model.external_power_available = snapshot.external_power_available;
    return changed;
}

void RefreshStatusMetrics(host_ui::StatusLayerModel& model, const runtime::InstalledAppCatalog& catalog,
                          device::Battery& battery) {
    const size_t memory_total = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    const size_t memory_free = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    model.memory_total_kib = static_cast<uint32_t>(memory_total / 1024U);
    model.memory_used_kib = static_cast<uint32_t>((memory_total - memory_free) / 1024U);

    constexpr uint32_t kSramCapabilities = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const size_t sram_total = heap_caps_get_total_size(kSramCapabilities);
    const size_t sram_free = heap_caps_get_free_size(kSramCapabilities);
    model.sram_total_kib = static_cast<uint32_t>(sram_total / 1024U);
    model.sram_used_kib = static_cast<uint32_t>((sram_total - sram_free) / 1024U);

    model.storage_total_kib = static_cast<uint32_t>(catalog.store_total_bytes / 1024U);
    model.storage_used_kib = static_cast<uint32_t>(catalog.store_used_bytes / 1024U);

    (void)RefreshBatteryStatus(model, battery);
}

void RefreshNetworkStatus(host_ui::StatusLayerModel& model, const device::WifiSnapshot& snapshot,
                          device::Cellular& cellular) {
    const auto cell = cellular.Snapshot();
    model.cellular_diagnostics = cell.diagnostics;
    model.cellular_state = cell.state;
    model.cellular_available = cell.available;
    model.cellular_enabled = cell.enabled;
    model.cellular_connected = cell.connected;
    model.cellular_switching = cell.switching;
    model.cellular_switch_failed = cell.switch_failed;
    model.cellular_sim_slot = cell.sim_slot;
    model.cellular_sim_pending = cell.sim_pending;
    model.cellular_sim_failed = cell.sim_failed;
    model.wifi_available = snapshot.available;
    model.wifi_enabled = snapshot.enabled;
    model.wifi_connected = snapshot.connected;
    model.wifi_connecting = snapshot.connection_state == device::WifiConnectionState::kConnecting;
}

void RefreshNetworkStatus(host_ui::StatusLayerModel& model, const device::Wifi& wifi, device::Cellular& cellular) {
    // Only the Host task uses this scratch snapshot. Construct the returned value
    // directly in PSRAM; assignment would materialize the network lists on the
    // caller's stack for the entire menu loop, including nested font installation.
    static MICROPIXEL_EXT_RAM_BSS device::WifiSnapshot snapshot;
    std::destroy_at(&snapshot);
    new (static_cast<void*>(&snapshot)) device::WifiSnapshot(wifi.Snapshot());
    RefreshNetworkStatus(model, snapshot, cellular);
}

host_ui::WifiBand HostWifiBand(device::WifiBand band) {
    switch (band) {
        case device::WifiBand::k2_4Ghz:
            return host_ui::WifiBand::k2_4Ghz;
        case device::WifiBand::k5Ghz:
            return host_ui::WifiBand::k5Ghz;
        case device::WifiBand::kUnknown:
        default:
            return host_ui::WifiBand::kUnknown;
    }
}

host_ui::WifiConnectionState HostWifiConnectionState(device::WifiConnectionState state) {
    switch (state) {
        case device::WifiConnectionState::kConnecting:
            return host_ui::WifiConnectionState::kConnecting;
        case device::WifiConnectionState::kConnected:
            return host_ui::WifiConnectionState::kConnected;
        case device::WifiConnectionState::kAuthenticationFailed:
            return host_ui::WifiConnectionState::kAuthenticationFailed;
        case device::WifiConnectionState::kAuthenticationTimedOut:
            return host_ui::WifiConnectionState::kAuthenticationTimedOut;
        case device::WifiConnectionState::kHandshakeTimedOut:
            return host_ui::WifiConnectionState::kHandshakeTimedOut;
        case device::WifiConnectionState::kNetworkNotFound:
            return host_ui::WifiConnectionState::kNetworkNotFound;
        case device::WifiConnectionState::kFailed:
            return host_ui::WifiConnectionState::kFailed;
        case device::WifiConnectionState::kDisconnected:
        default:
            return host_ui::WifiConnectionState::kDisconnected;
    }
}

host_ui::WifiNetworkModel MakeWifiNetworkModel(const device::WifiNetwork& network) {
    return host_ui::WifiNetworkModel{
        .ssid = network.ssid,
        .rssi = network.rssi,
        .channel = network.channel,
        .band = HostWifiBand(network.band),
        .secured = network.security == device::WifiSecurity::kSecured,
        .saved = network.saved,
        .connected = network.connected,
    };
}

host_ui::WifiSettingsModel MakeWifiSettingsModel(const device::WifiSnapshot& snapshot, uint64_t command_ack_us = 0) {
    host_ui::WifiSettingsModel model{
        .saved_network_count = snapshot.saved_network_count,
        .available_network_count = snapshot.available_network_count,
        .available = snapshot.available,
        .enabled = snapshot.enabled,
        .connected = snapshot.connected,
        .scanning = snapshot.scanning,
        .control_pending = snapshot.control_pending,
        .control_failed = snapshot.control_failed,
        .command_ack_us = command_ack_us,
        .connection_state = HostWifiConnectionState(snapshot.connection_state),
    };
    for (uint32_t index = 0U; index < snapshot.saved_network_count && index < model.saved_networks.size(); ++index) {
        model.saved_networks[index] = MakeWifiNetworkModel(snapshot.saved_networks[index]);
    }
    for (uint32_t index = 0U; index < snapshot.available_network_count && index < model.available_networks.size();
         ++index) {
        model.available_networks[index] = MakeWifiNetworkModel(snapshot.available_networks[index]);
    }
    return model;
}

bool SameWifiNetwork(const device::WifiNetwork& left, const device::WifiNetwork& right) {
    return left.ssid == right.ssid && left.rssi == right.rssi && left.channel == right.channel &&
           left.band == right.band && left.security == right.security && left.saved == right.saved &&
           left.connected == right.connected;
}

bool SameWifiSnapshot(const device::WifiSnapshot& left, const device::WifiSnapshot& right) {
    if (left.saved_network_count != right.saved_network_count ||
        left.available_network_count != right.available_network_count || left.available != right.available ||
        left.enabled != right.enabled || left.connected != right.connected || left.scanning != right.scanning ||
        left.control_pending != right.control_pending || left.control_failed != right.control_failed) {
        return false;
    }
    if (left.connection_state != right.connection_state) {
        return false;
    }
    for (uint32_t index = 0U; index < left.saved_network_count; ++index) {
        if (!SameWifiNetwork(left.saved_networks[index], right.saved_networks[index])) {
            return false;
        }
    }
    for (uint32_t index = 0U; index < left.available_network_count; ++index) {
        if (!SameWifiNetwork(left.available_networks[index], right.available_networks[index])) {
            return false;
        }
    }
    return true;
}

host_ui::SystemMenuModel MakeSystemMenuModel(const host_ui::StatusLayerModel& status,
                                             const runtime::InstalledAppCatalog& catalog,
                                             const host_ui::RemoteControlModel& remote_control,
                                             const char* effective_locale = "en") {
    return host_ui::SystemMenuModel{
        .cellular_available = status.cellular_available,
        .cellular_enabled = status.cellular_enabled,
        .cellular_connected = status.cellular_connected,
        .cellular_connecting = status.cellular_state == device::CellularState::kConnecting,
        .idle_power_action = status.idle_power_action,
        .locale = effective_locale,
        .language = host_ui::LocaleDisplayName(effective_locale),
        .installed_app_count = catalog.count,
        .auto_sleep_timeout_minutes = status.auto_sleep_timeout_minutes,
        .theme_mode = status.theme_mode,
        .wifi_available = status.wifi_available,
        .wifi_enabled = status.wifi_enabled,
        .wifi_connected = status.wifi_connected,
        .wifi_connecting = status.wifi_connecting,
        .remote_control_enabled = remote_control.enabled,
        .remote_control_connected =
            remote_control.connection_state == host_ui::RemoteControlConnectionState::kConnected,
        .firmware_update_available = remote_control.firmware_update_available,
        .latest_firmware_version = remote_control.latest_firmware_version,
        .firmware_update_message = remote_control.firmware_update_message,
        .firmware_update_state = remote_control.firmware_update_state,
    };
}

bool SameRemoteControlModel(const host_ui::RemoteControlModel& left, const host_ui::RemoteControlModel& right) {
    return left.service == right.service && left.device_id == right.device_id &&
           left.pairing_code == right.pairing_code && left.status_message == right.status_message &&
           left.pairing_expires_seconds == right.pairing_expires_seconds &&
           left.connection_state == right.connection_state && left.enabled == right.enabled &&
           left.pairing_code_pending == right.pairing_code_pending &&
           left.pairing_code_available == right.pairing_code_available &&
           left.latest_firmware_version == right.latest_firmware_version &&
           left.firmware_update_message == right.firmware_update_message &&
           left.firmware_release_notes_revision == right.firmware_release_notes_revision &&
           left.firmware_size_bytes == right.firmware_size_bytes &&
           left.firmware_processed_bytes == right.firmware_processed_bytes &&
           left.firmware_progress_percent == right.firmware_progress_percent &&
           left.firmware_update_state == right.firmware_update_state &&
           left.firmware_update_available == right.firmware_update_available &&
           left.firmware_update_installable == right.firmware_update_installable;
}

bool SameFirmwareUpdate(const host_ui::RemoteControlModel& left, const host_ui::RemoteControlModel& right) {
    return left.latest_firmware_version == right.latest_firmware_version &&
           left.firmware_update_message == right.firmware_update_message &&
           left.firmware_release_notes_revision == right.firmware_release_notes_revision &&
           left.firmware_size_bytes == right.firmware_size_bytes &&
           left.firmware_processed_bytes == right.firmware_processed_bytes &&
           left.firmware_progress_percent == right.firmware_progress_percent &&
           left.firmware_update_state == right.firmware_update_state &&
           left.firmware_update_available == right.firmware_update_available &&
           left.firmware_update_installable == right.firmware_update_installable;
}

bool FirmwareUpdateInProgress(host_ui::FirmwareUpdateState state) {
    return state == host_ui::FirmwareUpdateState::kDownloading || state == host_ui::FirmwareUpdateState::kVerifying ||
           state == host_ui::FirmwareUpdateState::kInstalling;
}

struct FirmwareUpdateSummary {
    bool in_progress;
    bool available;
};

[[gnu::noinline]] FirmwareUpdateSummary ReadFirmwareUpdate(remote_control::RemoteControlAgent& agent) {
    const auto snapshot = agent.Snapshot();
    return {FirmwareUpdateInProgress(snapshot.firmware_update_state), snapshot.firmware_update_available};
}

[[gnu::noinline]] void RefreshHallStatus(host_ui::SystemShell& shell, host_ui::StatusLayerModel& status,
                                         host::network::Network& network, device::Battery& battery) {
    RefreshNetworkStatus(status, network.WifiControl(), network.CellularControl());
    shell.UpdateHallStatusBar(MakeHallStatusBarModel(network, battery.Snapshot()));
}

[[gnu::noinline]] void InitializeHostSettings(host_ui::SystemSettingsStore& store, host_ui::StatusLayerModel& status,
                                              device::Wifi& wifi, device::Cellular& cellular,
                                              remote_control::RemoteControlAgent& agent) {
    auto settings = agent.Snapshot();
    if (store.ready() && !store.LoadRemoteControl(settings)) {
        ESP_LOGW(kTag, "Remote Control settings could not be restored; using disabled default");
        settings.enabled = false;
    }
    if (!agent.Start(settings.enabled)) {
        ESP_LOGW(kTag, "Remote Control agent is unavailable for this boot");
    }
    RefreshNetworkStatus(status, wifi, cellular);
}

TickType_t DeadlineWaitTimeout(int64_t deadline_us) {
    if (deadline_us == 0) {
        return portMAX_DELAY;
    }
    const int64_t remaining_us = deadline_us - esp_timer_get_time();
    if (remaining_us <= 0) {
        return 0U;
    }
    const uint64_t remaining_ms = (static_cast<uint64_t>(remaining_us) + 999U) / 1000U;
    const TickType_t timeout = pdMS_TO_TICKS(remaining_ms);
    return timeout == 0U ? 1U : timeout;
}

template <size_t Capacity>
void CopySystemInformationText(std::array<char, Capacity>& destination, const char* source) {
    destination.fill('\0');
    if (source != nullptr) {
        std::snprintf(destination.data(), destination.size(), "%s", source);
    }
}

host_ui::MemoryStatisticsModel ReadMemoryStatistics(uint32_t capabilities) {
    return host_ui::MemoryStatisticsModel{
        .total_kib = static_cast<uint32_t>(heap_caps_get_total_size(capabilities) / 1024U),
        .free_kib = static_cast<uint32_t>(heap_caps_get_free_size(capabilities) / 1024U),
        .minimum_free_kib = static_cast<uint32_t>(heap_caps_get_minimum_free_size(capabilities) / 1024U),
        .largest_free_block_kib = static_cast<uint32_t>(heap_caps_get_largest_free_block(capabilities) / 1024U),
    };
}

const char* ResetReasonText(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:
            return "Power on";
        case ESP_RST_EXT:
            return "External reset";
        case ESP_RST_SW:
            return "Software reset";
        case ESP_RST_PANIC:
            return "Panic";
        case ESP_RST_INT_WDT:
            return "Interrupt watchdog";
        case ESP_RST_TASK_WDT:
            return "Task watchdog";
        case ESP_RST_WDT:
            return "Watchdog";
        case ESP_RST_DEEPSLEEP:
            return "Deep sleep wake";
        case ESP_RST_BROWNOUT:
            return "Brownout";
        case ESP_RST_SDIO:
            return "SDIO reset";
        case ESP_RST_USB:
            return "USB reset";
        case ESP_RST_JTAG:
            return "JTAG reset";
        case ESP_RST_EFUSE:
            return "eFuse error";
        case ESP_RST_PWR_GLITCH:
            return "Power glitch";
        case ESP_RST_CPU_LOCKUP:
            return "CPU lockup";
        case ESP_RST_UNKNOWN:
        default:
            return "Unknown";
    }
}

void FillSystemInformationModel(host_ui::SystemInformationModel& model,
                                const host_ui::RemoteControlModel& remote_control, const device::BoardInfo& board_info,
                                bool firmware_update_view = false) {
    const esp_app_desc_t* description = esp_app_get_description();
    if (description != nullptr) {
        CopySystemInformationText(model.firmware_version, description->version);
        CopySystemInformationText(model.build_date, description->date);
        CopySystemInformationText(model.build_time, description->time);
        CopySystemInformationText(model.idf_version, description->idf_ver);
    }
    char elf_sha[65]{};
    (void)esp_app_get_elf_sha256(elf_sha, sizeof(elf_sha));
    std::snprintf(model.build_id.data(), model.build_id.size(), "%.8s", elf_sha);

    esp_chip_info_t chip{};
    esp_chip_info(&chip);
    std::snprintf(model.host_chip.data(), model.host_chip.size(), "%s Rev %u.%u", board_info.host_chip,
                  static_cast<unsigned>(chip.revision / 100U), static_cast<unsigned>(chip.revision % 100U));
    std::snprintf(model.cpu.data(), model.cpu.size(), "%u Core%s / %u MHz", static_cast<unsigned>(chip.cores),
                  chip.cores == 1U ? "" : "s", static_cast<unsigned>(CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ));
    CopySystemInformationText(model.wifi_coprocessor, board_info.wifi_coprocessor);
    std::array<uint8_t, 6> wifi_mac{};
    if (esp_wifi_get_mac(WIFI_IF_STA, wifi_mac.data()) == ESP_OK) {
        std::snprintf(model.wifi_mac.data(), model.wifi_mac.size(), "%02X:%02X:%02X:%02X:%02X:%02X",
                      static_cast<unsigned>(wifi_mac[0]), static_cast<unsigned>(wifi_mac[1]),
                      static_cast<unsigned>(wifi_mac[2]), static_cast<unsigned>(wifi_mac[3]),
                      static_cast<unsigned>(wifi_mac[4]), static_cast<unsigned>(wifi_mac[5]));
    } else {
        CopySystemInformationText(model.wifi_mac, "Unknown");
    }

    uint32_t flash_bytes = 0U;
    if (esp_flash_get_size(nullptr, &flash_bytes) == ESP_OK) {
        std::snprintf(model.flash_capacity.data(), model.flash_capacity.size(), "%" PRIu32 " MB",
                      flash_bytes / (1024U * 1024U));
    } else {
        CopySystemInformationText(model.flash_capacity, "Unknown");
    }

    CopySystemInformationText(model.panel, board_info.display.driver);
    CopySystemInformationText(model.display_interface, board_info.display.interface);
    std::snprintf(model.resolution.data(), model.resolution.size(), "%" PRIu32 " x %" PRIu32 " / %s",
                  board_info.display.width_pixels, board_info.display.height_pixels, board_info.display.pixel_format);
    CopySystemInformationText(model.touch_controller, board_info.touch_controller);
    CopySystemInformationText(model.graphics_acceleration, board_info.graphics_acceleration);
    CopySystemInformationText(model.last_reset, ResetReasonText(esp_reset_reason()));

    const uint64_t uptime_seconds = static_cast<uint64_t>(esp_timer_get_time()) / 1000000U;
    const uint64_t days = uptime_seconds / 86400U;
    const uint64_t hours = (uptime_seconds / 3600U) % 24U;
    const uint64_t minutes = (uptime_seconds / 60U) % 60U;
    if (days != 0U) {
        std::snprintf(model.uptime.data(), model.uptime.size(), "%" PRIu64 "d %" PRIu64 "h %" PRIu64 "m", days, hours,
                      minutes);
    } else {
        std::snprintf(model.uptime.data(), model.uptime.size(), "%" PRIu64 "h %" PRIu64 "m", hours, minutes);
    }

    constexpr uint32_t kInternalSramCapabilities = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    constexpr uint32_t kPsramCapabilities = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    model.internal_sram = ReadMemoryStatistics(kInternalSramCapabilities);
    model.psram = ReadMemoryStatistics(kPsramCapabilities);
    model.app_data_usage_available = false;
    model.app_data_total_bytes = 0U;
    model.app_data_used_bytes = 0U;
    model.app_data_available_bytes = 0U;
    if (!firmware_update_view) {
        const auto usage = runtime::ReadAppStorageUsage();
        if (usage) {
            model.app_data_total_bytes = usage->partition_bytes;
            model.app_data_used_bytes = usage->used_bytes;
            model.app_data_available_bytes = usage->available_bytes;
            model.app_data_usage_available = true;
        }
    }
    model.latest_firmware_version = remote_control.latest_firmware_version;
    model.firmware_update_message = remote_control.firmware_update_message;
    model.firmware_size_bytes = remote_control.firmware_size_bytes;
    model.firmware_processed_bytes = remote_control.firmware_processed_bytes;
    model.firmware_progress_percent = remote_control.firmware_progress_percent;
    model.firmware_update_state = remote_control.firmware_update_state;
    model.firmware_update_available = remote_control.firmware_update_available;
    model.firmware_update_installable = remote_control.firmware_update_installable;
    model.firmware_update_view = firmware_update_view;
}

host_ui::ExternalStorageStatus ExternalStorageStatusOf(runtime::ExternalStorageState state) {
    switch (state) {
        case runtime::ExternalStorageState::kReady:
            return host_ui::ExternalStorageStatus::kReady;
        case runtime::ExternalStorageState::kNotFormatted:
            return host_ui::ExternalStorageStatus::kNotFormatted;
        case runtime::ExternalStorageState::kUnsupportedFormat:
            return host_ui::ExternalStorageStatus::kUnsupportedFormat;
        case runtime::ExternalStorageState::kCorrupt:
            return host_ui::ExternalStorageStatus::kCorrupt;
        case runtime::ExternalStorageState::kUnavailable:
            return host_ui::ExternalStorageStatus::kUnavailable;
        case runtime::ExternalStorageState::kAbsent:
        default:
            return host_ui::ExternalStorageStatus::kAbsent;
    }
}

host_ui::StorageUsageModel StorageUsageOf(const runtime::StorageUsage& usage) {
    return host_ui::StorageUsageModel{
        .used_kib = static_cast<uint32_t>(usage.used_bytes / 1024U),
        .total_kib = static_cast<uint32_t>(usage.total_bytes / 1024U),
    };
}

void FillAppManagementModel(host_ui::AppManagementModel& model, const runtime::InstalledAppCatalog& catalog,
                            bool launch_available, bool uninstall_available) {
    // Refresh in place: returning a second 50-App model reserves another large
    // temporary in RunAppManagement's stack frame, including while it polls.
    std::construct_at(&model);
    model.app_count = std::min(catalog.count, host_ui::kMaxHallApps);
    model.launch_available = launch_available;
    model.uninstall_available = uninstall_available;
    // Formatting shares the "no AppSession" precondition with uninstall.
    model.format_available = uninstall_available;
    model.storage_total_kib = static_cast<uint32_t>(catalog.store_total_bytes / 1024U);
    model.storage_used_kib = static_cast<uint32_t>(catalog.store_used_bytes / 1024U);
    model.system_storage = StorageUsageOf(catalog.system_storage);
    model.external_storage = StorageUsageOf(catalog.external_storage);
    model.external_storage_status = ExternalStorageStatusOf(catalog.external_state);
    for (uint32_t index = 0U; index < model.app_count; ++index) {
        const runtime::InstalledApp& source = catalog.apps[index];
        model.apps[index] = host_ui::InstalledAppModel{
            .version = source.version.data(),
            .app_id = source.app_id.data(),
            .display_name = source.display_name.data(),
            .bundle_size_kib = source.bundle_size / 1024U,
            .external_storage = source.storage == runtime::AppStorage::kExternal,
        };
    }
    static_assert(host_ui::kMaxManagedComponents >= runtime::kMaxInstalledPackages);
    for (uint32_t i = 0U; i < catalog.inventory.count; ++i) {
        const auto& package = catalog.inventory.packages[i];
        if (!package.component) continue;
        model.components[model.component_count++] = host_ui::InstalledComponentModel{
            .version = package.version.data(),
            .app_id = package.app_id.data(),
            .display_name = package.display_name.data(),
            .bundle_size_kib = package.bundle_size / 1024U,
            .external_storage = package.external_storage,
        };
    }
}

void FillControlCatalog(const runtime::InstalledAppCatalog& catalog, control::CatalogSnapshot& snapshot) {
    std::construct_at(&snapshot);
    snapshot.inventory = catalog.inventory;
    snapshot.count = std::min(catalog.count, static_cast<uint32_t>(snapshot.apps.size()));
    snapshot.store_total_bytes = catalog.store_total_bytes;
    snapshot.store_used_bytes = catalog.store_used_bytes;
    for (uint32_t index = 0U; index < snapshot.count; ++index) {
        const runtime::InstalledApp& source = catalog.apps[index];
        auto& destination = snapshot.apps[index];
        std::snprintf(destination.app_id.data(), destination.app_id.size(), "%s", source.app_id.data());
        std::snprintf(destination.display_name.data(), destination.display_name.size(), "%s",
                      source.display_name.data());
        destination.version = source.version;
        destination.bundle_size = source.bundle_size;
        destination.sha256 = source.sha256;
    }
}

// Keep the 50-entry catalog snapshot out of long-lived caller stack frames.
// In particular, HostController::Run() does not return while the product is
// running, so an inlined/by-value snapshot temporary there would permanently
// consume roughly 7 KiB of the main task stack.
[[gnu::noinline]] void UpdateControlCatalog(control::ControlDispatcher& controls,
                                            const runtime::InstalledAppCatalog& catalog) {
    auto snapshot = MakePsramObject<control::CatalogSnapshot>();
    if (!snapshot) {
        ESP_LOGE(kTag, "failed to allocate control catalog snapshot");
        return;
    }
    FillControlCatalog(catalog, *snapshot);
    controls.UpdateInstalledApps(*snapshot);
}

const char* RemoteLifecycleText(AppLifecycleState state) {
    switch (state) {
        case AppLifecycleState::kStarting:
            return "starting";
        case AppLifecycleState::kForeground:
            return "foreground";
        case AppLifecycleState::kSuspending:
            return "suspending";
        case AppLifecycleState::kSuspended:
            return "suspended";
        case AppLifecycleState::kResuming:
            return "resuming";
        case AppLifecycleState::kStopping:
            return "stopping";
        case AppLifecycleState::kNotRunning:
        default:
            return "not_running";
    }
}

const char* AppStoreErrorText(runtime::AppStoreError error) {
    switch (error) {
        case runtime::AppStoreError::kUnavailable:
            return "app_store_unavailable";
        case runtime::AppStoreError::kCatalogCorrupt:
            return "app_catalog_corrupt";
        case runtime::AppStoreError::kInvalidPackage:
            return "package_invalid";
        case runtime::AppStoreError::kIncompatibleAotTarget:
            return "package_aot_target_incompatible";
        case runtime::AppStoreError::kHashMismatch:
            return "package_hash_mismatch";
        case runtime::AppStoreError::kAppIdMismatch:
            return "package_app_id_mismatch";
        case runtime::AppStoreError::kCatalogFull:
            return "app_catalog_full";
        case runtime::AppStoreError::kNoSpace:
            return "app_store_full";
        case runtime::AppStoreError::kFlashWrite:
            return "app_store_write_failed";
        case runtime::AppStoreError::kCommitFailed:
            return "app_catalog_commit_failed";
        case runtime::AppStoreError::kUntrustedComponent:
            return "component_signature_required";
        case runtime::AppStoreError::kComponentActive:
            return "component_active";
        case runtime::AppStoreError::kNotFound:
        default:
            return "app_not_found";
    }
}

const char* AppControllerErrorText(AppControllerError error) {
    switch (error) {
        case AppControllerError::kUnavailable:
            return "app_runtime_unavailable";
        case AppControllerError::kAppAlreadyActive:
            return "app_already_active";
        case AppControllerError::kPthreadConfiguration:
            return "app_thread_configuration_failed";
        case AppControllerError::kPthreadAttributes:
            return "app_thread_attributes_failed";
        case AppControllerError::kThreadCreation:
            return "app_thread_creation_failed";
        case AppControllerError::kThreadJoin:
            return "app_thread_join_failed";
        case AppControllerError::kInvalidState:
            return "app_invalid_lifecycle_state";
        case AppControllerError::kSuspendTimeout:
            return "app_suspend_timeout";
        case AppControllerError::kResumeFailed:
            return "app_resume_failed";
        case AppControllerError::kTerminationTimeout:
        default:
            return "app_termination_timeout";
    }
}

void AddAppDiagnostic(control::HostResult& result, const runtime::AppRunOutcome& outcome) {
    result.has_diagnostic = true;
    std::snprintf(result.diagnostic.app_id.data(), result.diagnostic.app_id.size(), "%s", outcome.app_id.data());
    std::snprintf(result.diagnostic.phase.data(), result.diagnostic.phase.size(), "%s",
                  runtime::AppSessionErrorPhase(outcome.error));
    std::snprintf(result.diagnostic.code.data(), result.diagnostic.code.size(), "%s",
                  runtime::AppSessionErrorCode(outcome.error));
    std::snprintf(result.diagnostic.detail.data(), result.diagnostic.detail.size(), "%s", outcome.detail.data());
    result.diagnostic.exit_code = outcome.exit_code;
    result.diagnostic.has_exit_code = outcome.has_exit_code;
}

struct RemoteCommandPump final {
    bool (*poll)(void*){};
    bool (*poll_modal)(void*){};
    bool (*requires_periodic_poll)(void*){};
    void (*check_store)(void*){};
    bool (*has_app_updates)(void*){};
    uint8_t (*store_check_state)(void*){};
    host::StoreUpdateRequestState (*store_update_request_state)(void*){};
    void (*fill_store)(void*, host_ui::AppManagementModel&){};
    void (*update_store_app)(void*, const char*){};
    void* context{};
    bool unwind_requested{};

    [[nodiscard]] bool Process(bool modal = false) {
        if (modal) {
            if (poll_modal) (void)poll_modal(context);
            return false;
        }
        if (!unwind_requested && poll != nullptr) {
            unwind_requested = poll(context);
        }
        return unwind_requested;
    }

    [[nodiscard]] bool RequiresPeriodicPoll() const {
        return requires_periodic_poll != nullptr && requires_periodic_poll(context);
    }
};

// Destructive App Management operations the menu hands back to the Host; both
// require that no AppSession exists.
struct AppManagementUninstallHandler final {
    bool (*uninstall)(void*, uint32_t){};
    bool (*format_external)(void*){};
    bool (*set_locale)(void*, const char*){};
    bool (*stop_for_language)(void*){};
    void (*locale_applied)(void*){};
    void* context{};
    bool available{};

    [[nodiscard]] bool Uninstall(uint32_t app_index) const {
        return available && uninstall != nullptr && uninstall(context, app_index);
    }
    [[nodiscard]] bool FormatExternal() const {
        return available && format_external != nullptr && format_external(context);
    }
};

TickType_t RemoteAwareTimeout(TickType_t timeout, const RemoteCommandPump* command_pump) {
    constexpr TickType_t kMaximumWait = pdMS_TO_TICKS(250U);
    return command_pump != nullptr && command_pump->RequiresPeriodicPoll() && timeout > kMaximumWait ? kMaximumWait
                                                                                                     : timeout;
}

bool RunWifiSettings(host_ui::SystemShell& shell, device::Wifi& wifi, device::Cellular& cellular,
                     host_ui::StatusLayerModel& status_model, RemoteCommandPump* command_pump);

[[nodiscard]] constexpr host_power::ShutdownEnd ShutdownEndFor(host_ui::PowerMenuChoice choice) {
    switch (choice) {
        case host_ui::PowerMenuChoice::kRestart:
            return host_power::ShutdownEnd::kRestart;
        case host_ui::PowerMenuChoice::kTransportMode:
            return host_power::ShutdownEnd::kTransportMode;
        case host_ui::PowerMenuChoice::kPowerOff:
            break;
    }
    return host_power::ShutdownEnd::kPowerOff;
}

[[nodiscard]] constexpr const char* ShutdownEndText(host_power::ShutdownEnd end) {
    switch (end) {
        case host_power::ShutdownEnd::kTransportMode:
            return "transport mode";
        case host_power::ShutdownEnd::kRestart:
            return "restart";
        case host_power::ShutdownEnd::kPowerOff:
            break;
    }
    return "power-off";
}

// The power menu of a long press of the power key, a modal loop like the status layer:
// with an App on the screen the App is suspended for the time the menu is up and resumed
// unless the choice ends the run. Returns the choice, or nullopt when the menu was
// dismissed or could not be shown. A click of the key while the menu is up closes it
// instead of putting the board to sleep.
// A firmware update rules over every entry and every choice: the menu does not open while
// one runs, and a choice that arrives after one started behind the menu ends the menu
// without being acted on. Off, restart and transport mode in the middle of an update
// would cut it short. Checked here, so that the Hall behind an App and the Hall without
// one get the same answer.
// RunPowerMenuLoop: named apart from the member that applies its result.
[[nodiscard]] std::optional<host_ui::PowerMenuChoice> RunPowerMenuLoop(
    host_ui::SystemShell& shell, AppController* controller, remote_control::RemoteControlAgent& remote_control,
    std::unique_lock<std::mutex>& shutdown_reservation, RemoteCommandPump* command_pump = nullptr) {
    if (FirmwareUpdateInProgress(remote_control.Snapshot().firmware_update_state)) {
        ESP_LOGW(kTag, "power menu ignored while firmware update is in progress");
        return std::nullopt;
    }
    shell.NotifyUserActivity();
    if (controller != nullptr && controller->state() != AppLifecycleState::kSuspended) {
        const auto suspend_result = controller->Suspend(pdMS_TO_TICKS(500));
        if (!suspend_result) {
            ESP_LOGE(kTag, "failed to suspend App for the power menu: error=%u",
                     static_cast<unsigned>(suspend_result.error()));
            return std::nullopt;
        }
        shell.StopWatchingGuestActions();
    }
    const auto show_result = shell.ShowPowerMenu();
    if (!show_result) {
        ESP_LOGW(kTag, "could not show the power menu: error=%u", static_cast<unsigned>(show_result.error()));
        if (controller != nullptr) {
            (void)controller->Resume();
            shell.WatchGuestActions();
        }
        return std::nullopt;
    }
    std::optional<host_ui::PowerMenuChoice> choice;
    for (;;) {
        // The menu is modal: Remote Control keeps being served behind it, and neither a
        // power transition nor an update may unwind it. An active input sequence also
        // needs the periodic timeout, or its next step waits for a key press that the
        // menu keeps from arriving. A caller without a pump keeps its previous behaviour.
        const auto action = shell.PollAction(RemoteAwareTimeout(portMAX_DELAY, command_pump));
        if (command_pump != nullptr) {
            (void)command_pump->Process(true);
        }
        if (!action.has_value()) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kPowerMenuSelection) {
            if (action->value <= static_cast<uint32_t>(host_ui::PowerMenuChoice::kTransportMode)) {
                auto reservation = remote_control.TryReserveFirmwareOperation();
                if (!reservation || FirmwareUpdateInProgress(remote_control.Snapshot().firmware_update_state)) {
                    ESP_LOGW(kTag, "power menu choice ignored while firmware update is in progress");
                } else {
                    shutdown_reservation = std::move(reservation);
                    choice = static_cast<host_ui::PowerMenuChoice>(action->value);
                }
            }
            break;
        }
        if (action->type == host_ui::SystemUiActionType::kDismissPowerMenu ||
            action->type == host_ui::SystemUiActionType::kPowerOffRequested) {
            // A power-off requested from elsewhere, the idle timeout for one, waits for
            // the menu and is then found pending by the loop that called.
            break;
        }
        if (action->type == host_ui::SystemUiActionType::kPowerButtonPressed) {
            (void)shell.ConsumePowerButtonPressed();
            break;
        }
        if (action->type == host_ui::SystemUiActionType::kPowerLongPress) {
            (void)shell.ConsumePowerLongPress();
            break;
        }
    }
    shell.DismissPowerMenu();
    if (controller == nullptr || choice.has_value() || shell.PowerTransitionRequested()) {
        return choice;
    }
    const auto resume_result = controller->Resume();
    if (!resume_result) {
        ESP_LOGE(kTag, "failed to resume App after the power menu: error=%u",
                 static_cast<unsigned>(resume_result.error()));
        (void)controller->RequestStop();
        return std::nullopt;
    }
    shell.WatchGuestActions();
    return std::nullopt;
}

// For the loops that run without an App in the foreground: the menu, then its choice.
void RunPowerMenuWithoutApp(host_ui::SystemShell& shell, device::Power& power, HostPowerStateMachine& power_state,
                            remote_control::RemoteControlAgent& remote_control) {
    std::unique_lock<std::mutex> shutdown_reservation;
    const auto choice = RunPowerMenuLoop(shell, nullptr, remote_control, shutdown_reservation);
    if (choice.has_value()) {
        host_power::RunBasicShutdownFor(shell, power, power_state, remote_control, ShutdownEndFor(*choice));
    }
}

bool RunStatusLayer(host_ui::SystemShell& shell, AppController* controller, device::Battery& battery,
                    device::Wifi& wifi, device::Cellular& cellular, host_ui::StatusLayerModel& model,
                    const runtime::InstalledAppCatalog& catalog, host_ui::SystemSettingsStore& settings_store,
                    RemoteCommandPump* command_pump, remote_control::RemoteControlAgent& remote_control,
                    uint64_t trigger_timestamp_us, bool open_cellular_settings = false) {
    if (controller != nullptr) {
        auto suspend_result = controller->Suspend(pdMS_TO_TICKS(500));
        if (!suspend_result) {
            ESP_LOGE(kTag, "failed to suspend App for status layer: error=%u",
                     static_cast<unsigned>(suspend_result.error()));
            return false;
        }
        shell.StopWatchingGuestActions();
    }
    RefreshStatusMetrics(model, catalog, battery);
    RefreshNetworkStatus(model, wifi, cellular);
    auto initial_model = model;
    initial_model.open_cellular_settings = open_cellular_settings;
    if (open_cellular_settings) cellular.RequestSimRefresh();
    auto show_result = shell.ShowStatusLayer(initial_model, trigger_timestamp_us);
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show status layer: error=%u", static_cast<unsigned>(show_result.error()));
        if (controller == nullptr) {
            return false;
        }
        auto resume_result = controller->Resume();
        if (resume_result) {
            shell.WatchGuestActions();
        }
        return resume_result.has_value();
    }
    CpuUsageSampler paused_cpu_sampler;
    paused_cpu_sampler.Reset();
    (void)paused_cpu_sampler.Sample();
    int64_t next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
    int64_t next_battery_sample_us = esp_timer_get_time() + kBatterySamplePeriodUs;
    bool close = false;
    bool open_wifi_settings = false;
    bool settings_changed = false;
    uint64_t close_trigger_timestamp_us = 0U;
    while (!close) {
        const TickType_t timeout =
            model.performance_overlay_enabled ? DeadlineWaitTimeout(next_performance_sample_us) : pdMS_TO_TICKS(250);
        const auto action = shell.PollAction(RemoteAwareTimeout(timeout, command_pump));
        if (command_pump != nullptr && command_pump->Process()) {
            close = true;
            continue;
        }
        if (!action.has_value()) {
            const int64_t now_us = esp_timer_get_time();
            if (now_us >= next_battery_sample_us) {
                if (RefreshBatteryStatus(model, battery)) {
                    shell.UpdateStatusLayer(model);
                }
                next_battery_sample_us = now_us + kBatterySamplePeriodUs;
            }
            if (model.performance_overlay_enabled && now_us >= next_performance_sample_us) {
                shell.UpdatePerformanceOverlay(true, paused_cpu_sampler.Sample());
                next_performance_sample_us = now_us + kPerformanceSamplePeriodUs;
            }
            continue;
        }
        bool controls_changed = false;
        switch (action->type) {
            case host_ui::SystemUiActionType::kCloseStatusLayer:
            case host_ui::SystemUiActionType::kSuspendToHall:
                close_trigger_timestamp_us = action->timestamp_us;
                close = true;
                break;
            case host_ui::SystemUiActionType::kSetBrightness: {
                const uint8_t brightness_percent = static_cast<uint8_t>(action->value <= 100U ? action->value : 100U);
                settings_changed = settings_changed || model.brightness_percent != brightness_percent;
                model.brightness_percent = brightness_percent;
                shell.ApplyBrightness(model.brightness_percent);
                break;
            }
            case host_ui::SystemUiActionType::kSetVolume: {
                const uint8_t volume_percent = static_cast<uint8_t>(action->value <= 100U ? action->value : 100U);
                settings_changed = settings_changed || model.volume_percent != volume_percent;
                model.volume_percent = volume_percent;
                shell.ApplyVolume(model.volume_percent);
                break;
            }
            case host_ui::SystemUiActionType::kTogglePerformanceOverlay:
                model.performance_overlay_enabled = !model.performance_overlay_enabled;
                settings_changed = true;
                if (model.performance_overlay_enabled) {
                    paused_cpu_sampler.Reset();
                    (void)paused_cpu_sampler.Sample();
                    next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                    shell.UpdatePerformanceOverlay(true, host_ui::CpuUsageSample{});
                } else {
                    shell.UpdatePerformanceOverlay(false, host_ui::CpuUsageSample{});
                }
                controls_changed = true;
                break;
            case host_ui::SystemUiActionType::kNetworkStateChanged:
                RefreshNetworkStatus(model, wifi, cellular);
                controls_changed = true;
                break;
            case host_ui::SystemUiActionType::kBatteryStateChanged:
                controls_changed = RefreshBatteryStatus(model, battery);
                next_battery_sample_us = esp_timer_get_time() + kBatterySamplePeriodUs;
                break;
            case host_ui::SystemUiActionType::kRefreshCellularSim:
                cellular.RequestSimRefresh();
                RefreshNetworkStatus(model, wifi, cellular);
                controls_changed = true;
                break;
            case host_ui::SystemUiActionType::kSetCellularSimSlot: {
                if (ReadFirmwareUpdate(remote_control).in_progress || action->value > 1U) break;
                const auto result = cellular.SetSimSlot(static_cast<device::CellularSimSlot>(action->value));
                if (!result) ESP_LOGW(kTag, "SIM switch rejected: error=%u", static_cast<unsigned>(result.error()));
                RefreshNetworkStatus(model, wifi, cellular);
                controls_changed = true;
                break;
            }
            case host_ui::SystemUiActionType::kSetCellularEnabled: {
                // Acknowledge both acceptance and rejection so the UI can release
                // its local latch even if an OTA hold rejects the request.
                model.cellular_command_ack_us = action->timestamp_us;
                const auto result = cellular.SetEnabled(action->value != 0);
                if (!result)
                    ESP_LOGW(kTag, "cellular mode switch rejected: error=%u", static_cast<unsigned>(result.error()));
                RefreshNetworkStatus(model, wifi, cellular);
                controls_changed = true;
                break;
            }
            case host_ui::SystemUiActionType::kOpenWifiSettings:
                open_wifi_settings = true;
                close = true;
                break;
            case host_ui::SystemUiActionType::kOpenStatusLayer:
                break;
            default:
                ESP_LOGW(kTag, "ignored action=%u while status layer is visible", static_cast<unsigned>(action->type));
                break;
        }
        if (!close && controls_changed) {
            shell.UpdateStatusLayer(model);
        }
        const int64_t now_us = esp_timer_get_time();
        if (!close && model.performance_overlay_enabled && now_us >= next_performance_sample_us) {
            shell.UpdatePerformanceOverlay(true, paused_cpu_sampler.Sample());
            next_performance_sample_us = now_us + kPerformanceSamplePeriodUs;
        }
    }

    shell.LeaveStatusLayer(close_trigger_timestamp_us);
    if (settings_changed && settings_store.ready() && !settings_store.Save(model)) {
        ESP_LOGW(kTag, "Host settings changed but could not be persisted");
    }
    const bool wifi_settings_ok = !open_wifi_settings || RunWifiSettings(shell, wifi, cellular, model, command_pump);
    if (controller == nullptr) {
        return wifi_settings_ok;
    }
    if (shell.PowerTransitionRequested()) {
        return wifi_settings_ok;
    }
    auto resume_result = controller->Resume();
    if (!resume_result) {
        ESP_LOGE(kTag, "failed to resume App after status layer: error=%u",
                 static_cast<unsigned>(resume_result.error()));
        (void)controller->RequestStop();
        return false;
    }
    shell.WatchGuestActions();
    return wifi_settings_ok;
}

bool RunWifiSettings(host_ui::SystemShell& shell, device::Wifi& wifi, device::Cellular& cellular,
                     host_ui::StatusLayerModel& status_model, RemoteCommandPump* command_pump) {
    struct Workspace {
        device::WifiSnapshot snapshot;
        device::WifiSnapshot refreshed;
        host_ui::WifiSettingsModel model;
    };
    static MICROPIXEL_EXT_RAM_BSS Workspace workspace;
    auto& snapshot = workspace.snapshot;
    const auto read_snapshot = [&wifi](device::WifiSnapshot& destination) {
        destination.~WifiSnapshot();
        new (&destination) device::WifiSnapshot(wifi.Snapshot());
    };
    const auto make_model = [&workspace = workspace](uint64_t ack) -> const host_ui::WifiSettingsModel& {
        workspace.model.~WifiSettingsModel();
        new (&workspace.model) host_ui::WifiSettingsModel(MakeWifiSettingsModel(workspace.snapshot, ack));
        return workspace.model;
    };
    read_snapshot(snapshot);
    RefreshNetworkStatus(status_model, snapshot, cellular);
    auto show_result = shell.ShowWifiSettings(make_model(0));
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show Wi-Fi settings: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }

    uint64_t command_ack_us = 0;
    bool scan_view = false;
    bool scan_cycle_active = false;
    int64_t next_scan_request_us = 0;
    for (;;) {
        const TickType_t timeout =
            scan_view && snapshot.enabled ? DeadlineWaitTimeout(next_scan_request_us) : portMAX_DELAY;
        const auto action = shell.PollAction(RemoteAwareTimeout(timeout, command_pump));
        if (command_pump != nullptr && command_pump->Process()) {
            read_snapshot(snapshot);
            RefreshNetworkStatus(status_model, snapshot, cellular);
            shell.LeaveWifiSettings();
            return true;
        }
        bool refresh_snapshot = false;
        bool acknowledge_switch = false;
        if (action.has_value()) {
            std::expected<void, device::WifiError> operation{};
            switch (action->type) {
                case host_ui::SystemUiActionType::kCloseWifiSettings:
                case host_ui::SystemUiActionType::kSuspendToHall:
                    read_snapshot(snapshot);
                    RefreshNetworkStatus(status_model, snapshot, cellular);
                    shell.LeaveWifiSettings();
                    return true;
                case host_ui::SystemUiActionType::kOpenWifiNetworkScan:
                    scan_view = true;
                    scan_cycle_active = snapshot.scanning;
                    next_scan_request_us = 0;
                    operation = wifi.RequestScan();
                    if (!operation) {
                        next_scan_request_us = esp_timer_get_time() + kWifiScanRetryDelayUs;
                    }
                    break;
                case host_ui::SystemUiActionType::kCloseWifiNetworkScan:
                    scan_view = false;
                    scan_cycle_active = false;
                    next_scan_request_us = 0;
                    break;
                case host_ui::SystemUiActionType::kSetWifiEnabled:
                    command_ack_us = action->timestamp_us;
                    acknowledge_switch = refresh_snapshot = true;
                    operation = wifi.SetEnabled(action->value != 0U);
                    break;
                case host_ui::SystemUiActionType::kConnectSavedWifi:
                    operation = wifi.ConnectSaved(action->text.data());
                    break;
                case host_ui::SystemUiActionType::kConnectNewWifi:
                    operation = wifi.Connect(action->text.data(), action->secret.data());
                    break;
                case host_ui::SystemUiActionType::kDisconnectWifi:
                    operation = wifi.Disconnect();
                    break;
                case host_ui::SystemUiActionType::kForgetWifi:
                    operation = wifi.Forget(action->text.data());
                    break;
                case host_ui::SystemUiActionType::kNetworkStateChanged:
                    refresh_snapshot = true;
                    break;
                default:
                    ESP_LOGW(kTag, "ignored action=%u while Wi-Fi settings are visible",
                             static_cast<unsigned>(action->type));
                    break;
            }
            if (!operation) {
                ESP_LOGW(kTag, "Wi-Fi action=%u failed: error=%u", static_cast<unsigned>(action->type),
                         static_cast<unsigned>(operation.error()));
            }
        }

        if (refresh_snapshot) {
            auto& refreshed = workspace.refreshed;
            read_snapshot(refreshed);
            if (acknowledge_switch || !SameWifiSnapshot(snapshot, refreshed)) {
                snapshot = refreshed;
                RefreshNetworkStatus(status_model, snapshot, cellular);
                shell.UpdateWifiSettings(make_model(command_ack_us));
            }
        }
        if (!scan_view || !snapshot.enabled) {
            continue;
        }
        if (snapshot.scanning) {
            scan_cycle_active = true;
            continue;
        }
        const int64_t now_us = esp_timer_get_time();
        if (scan_cycle_active) {
            scan_cycle_active = false;
            next_scan_request_us = now_us + kWifiScanRefreshDelayUs;
            continue;
        }
        if (next_scan_request_us != 0 && now_us >= next_scan_request_us &&
            snapshot.connection_state == device::WifiConnectionState::kConnecting) {
            next_scan_request_us = now_us + kWifiScanRetryDelayUs;
            continue;
        }
        if (next_scan_request_us != 0 && now_us >= next_scan_request_us) {
            if (const auto scan_result = wifi.RequestScan(); !scan_result) {
                ESP_LOGW(kTag, "periodic Wi-Fi scan failed: error=%u", static_cast<unsigned>(scan_result.error()));
                next_scan_request_us = now_us + kWifiScanRetryDelayUs;
            } else {
                next_scan_request_us = 0;
            }
        }
    }
}

bool RunFirmwareUpdate(host_ui::SystemShell& shell, remote_control::RemoteControlAgent& remote_control,
                       RemoteCommandPump* command_pump) {
    host_ui::RemoteControlModel remote_model = remote_control.Snapshot();
    auto information = MakePsramObject<host_ui::SystemInformationModel>();
    if (!information) return false;
    FillSystemInformationModel(*information, remote_model, remote_control.BoardInfo(), true);
    remote_control.CopyFirmwareReleaseNotes(information->firmware_release_notes,
                                            remote_model.firmware_release_notes_revision);
    const auto show_result = shell.ShowSystemInformation(*information);
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show Firmware Update: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }
    bool request_pending = FirmwareUpdateInProgress(remote_model.firmware_update_state);
    for (;;) {
        const auto action = shell.PollAction(pdMS_TO_TICKS(100U));
        const host_ui::RemoteControlModel latest = remote_control.Snapshot();
        if (!SameFirmwareUpdate(remote_model, latest)) {
            remote_model = latest;
            request_pending = FirmwareUpdateInProgress(remote_model.firmware_update_state);
            FillSystemInformationModel(*information, remote_model, remote_control.BoardInfo(), true);
            remote_control.CopyFirmwareReleaseNotes(information->firmware_release_notes,
                                                    remote_model.firmware_release_notes_revision);
            shell.UpdateSystemInformation(*information);
        }
        if (shell.PowerOffRequested()) {
            if (request_pending || FirmwareUpdateInProgress(remote_model.firmware_update_state)) {
                (void)shell.ConsumePowerOffRequested();
                shell.NotifyPowerCycleCompleted();
                ESP_LOGW(kTag, "power off ignored while firmware update is in progress");
                continue;
            }
            if (command_pump != nullptr) {
                (void)command_pump->Process();
            }
            shell.LeaveSystemInformation();
            return true;
        }
        if (shell.PowerButtonPressed()) {
            if (request_pending || FirmwareUpdateInProgress(remote_model.firmware_update_state)) {
                (void)shell.ConsumePowerButtonPressed();
                ESP_LOGW(kTag, "power button ignored while firmware update is in progress");
                continue;
            }
            if (command_pump != nullptr) {
                (void)command_pump->Process();
            }
            shell.LeaveSystemInformation();
            return true;
        }
        if (shell.PowerLongPressPending()) {
            // The power menu has no place over a firmware download.
            (void)shell.ConsumePowerLongPress();
        }
        if (!FirmwareUpdateInProgress(remote_model.firmware_update_state) && command_pump != nullptr &&
            command_pump->Process()) {
            shell.LeaveSystemInformation();
            return true;
        }
        if (!action.has_value()) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kCloseSystemInformation ||
            action->type == host_ui::SystemUiActionType::kSuspendToHall) {
            if (request_pending || FirmwareUpdateInProgress(remote_model.firmware_update_state)) {
                continue;
            }
            shell.LeaveSystemInformation();
            return true;
        }
        if (action->type == host_ui::SystemUiActionType::kInstallFirmwareUpdate) {
            if (FirmwareUpdateInProgress(remote_model.firmware_update_state)) {
                continue;
            }
            request_pending = remote_control.RequestFirmwareUpdate();
            if (!request_pending) {
                ESP_LOGW(kTag, "firmware update request was rejected");
            }
            continue;
        }
        ESP_LOGW(kTag, "ignored action=%u while Firmware Update is visible", static_cast<unsigned>(action->type));
    }
}

bool RunSystemInformation(host_ui::SystemShell& shell, remote_control::RemoteControlAgent& remote_control,
                          RemoteCommandPump* command_pump) {
    host_ui::RemoteControlModel remote_model = remote_control.Snapshot();
    auto information = MakePsramObject<host_ui::SystemInformationModel>();
    if (!information) return false;
    FillSystemInformationModel(*information, remote_model, remote_control.BoardInfo());
    remote_control.CopyFirmwareReleaseNotes(information->firmware_release_notes,
                                            remote_model.firmware_release_notes_revision);
    const auto show_result = shell.ShowSystemInformation(*information);
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show System Information: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }
    for (;;) {
        const auto action = shell.PollAction(RemoteAwareTimeout(pdMS_TO_TICKS(250U), command_pump));
        if (command_pump != nullptr && command_pump->Process()) {
            shell.LeaveSystemInformation();
            return true;
        }
        const host_ui::RemoteControlModel latest = remote_control.Snapshot();
        if (FirmwareUpdateInProgress(latest.firmware_update_state)) {
            shell.LeaveSystemInformation();
            return RunFirmwareUpdate(shell, remote_control, command_pump);
        }
        if (!SameFirmwareUpdate(remote_model, latest)) {
            remote_model = latest;
            FillSystemInformationModel(*information, remote_model, remote_control.BoardInfo());
            remote_control.CopyFirmwareReleaseNotes(information->firmware_release_notes,
                                                    remote_model.firmware_release_notes_revision);
            shell.UpdateSystemInformation(*information);
        }
        if (!action.has_value()) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kCloseSystemInformation ||
            action->type == host_ui::SystemUiActionType::kSuspendToHall) {
            shell.LeaveSystemInformation();
            return true;
        }
        if (action->type == host_ui::SystemUiActionType::kInstallFirmwareUpdate) {
            shell.LeaveSystemInformation();
            return RunFirmwareUpdate(shell, remote_control, command_pump);
        }
        ESP_LOGW(kTag, "ignored action=%u while System Information is visible", static_cast<unsigned>(action->type));
    }
}

bool RunRemoteControlSettings(host_ui::SystemShell& shell, host_ui::SystemSettingsStore& settings_store,
                              remote_control::RemoteControlAgent& remote_control, host_ui::RemoteControlModel& model,
                              RemoteCommandPump* command_pump) {
    const auto show_result = shell.ShowRemoteControl(model);
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show Remote Control: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }
    for (;;) {
        const auto action = shell.PollAction(pdMS_TO_TICKS(250U));
        if (command_pump != nullptr && command_pump->Process()) {
            shell.LeaveRemoteControl();
            return true;
        }
        const host_ui::RemoteControlModel latest = remote_control.Snapshot();
        if (!SameRemoteControlModel(model, latest)) {
            model = latest;
            shell.UpdateRemoteControl(model);
        }
        if (!action.has_value()) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kCloseRemoteControl ||
            action->type == host_ui::SystemUiActionType::kSuspendToHall) {
            shell.LeaveRemoteControl();
            return true;
        }
        if (action->type == host_ui::SystemUiActionType::kSetRemoteControlEnabled) {
            const bool enabled = action->value != 0U;
            if (!remote_control.SetEnabled(enabled)) {
                ESP_LOGW(kTag, "Remote Control enabled command queue is full");
            }
            model = remote_control.Snapshot();
            if (settings_store.ready() && !settings_store.SaveRemoteControl(model)) {
                ESP_LOGW(kTag, "Remote Control enabled state could not be persisted");
            }
            shell.UpdateRemoteControl(model);
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kGenerateRemoteControlPairingCode) {
            ESP_LOGI(kTag, "Remote Control pairing action received from System UI");
            const bool queued = remote_control.RequestPairingCode();
            ESP_LOGI(kTag, "Remote Control pairing command enqueue result: %s", queued ? "queued" : "full");
            if (!queued) {
                ESP_LOGW(kTag, "Remote Control pairing command queue is full");
            }
            model = remote_control.Snapshot();
            shell.UpdateRemoteControl(model);
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kCancelRemoteControlPairingCode) {
            if (!remote_control.CancelPairingCode()) {
                ESP_LOGW(kTag, "Remote Control pairing cancellation queue is full");
            }
            model = remote_control.Snapshot();
            shell.UpdateRemoteControl(model);
            continue;
        }
        ESP_LOGW(kTag, "ignored action=%u while Remote Control is visible", static_cast<unsigned>(action->type));
    }
}

bool SupportedAutoSleepTimeout(uint32_t minutes) {
    return minutes == 1U || minutes == 5U || minutes == 10U || minutes == 30U;
}

bool RunPowerManagement(host_ui::SystemShell& shell, host_ui::StatusLayerModel& status_model,
                        host_ui::SystemSettingsStore& settings_store, RemoteCommandPump* command_pump) {
    auto model = host_ui::PowerManagementModel{
        .auto_sleep_timeout_minutes = status_model.auto_sleep_timeout_minutes,
        .idle_power_action = status_model.idle_power_action,
    };
    const auto show_result = shell.ShowPowerManagement(model);
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show Power Management: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }
    for (;;) {
        const auto action = shell.PollAction(RemoteAwareTimeout(portMAX_DELAY, command_pump));
        if (command_pump != nullptr && command_pump->Process()) {
            shell.LeavePowerManagement();
            return true;
        }
        if (!action.has_value()) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kClosePowerManagement ||
            action->type == host_ui::SystemUiActionType::kSuspendToHall) {
            shell.LeavePowerManagement();
            return true;
        }

        if (status_model.idle_power_action == device::IdlePowerAction::kDisabled) {
            continue;
        }
        uint8_t next_timeout = status_model.auto_sleep_timeout_minutes;
        if (action->type == host_ui::SystemUiActionType::kSetAutoSleepEnabled) {
            next_timeout = action->value != 0U ? host_ui::kDefaultAutoSleepTimeoutMinutes : 0U;
        } else if (action->type == host_ui::SystemUiActionType::kSetAutoSleepTimeout &&
                   SupportedAutoSleepTimeout(action->value)) {
            next_timeout = static_cast<uint8_t>(action->value);
        } else {
            ESP_LOGW(kTag, "ignored action=%u while Power Management is visible", static_cast<unsigned>(action->type));
            continue;
        }

        if (next_timeout == status_model.auto_sleep_timeout_minutes) {
            continue;
        }
        status_model.auto_sleep_timeout_minutes = next_timeout;
        model.auto_sleep_timeout_minutes = next_timeout;
        shell.SetAutoSleepTimeout(next_timeout);
        shell.UpdatePowerManagement(model);
        if (settings_store.ready() && !settings_store.Save(status_model)) {
            ESP_LOGW(kTag, "Auto sleep setting changed but could not be persisted");
        }
    }
}

bool RunAppearance(host_ui::SystemShell& shell, host_ui::StatusLayerModel& status_model,
                   host_ui::SystemSettingsStore& settings_store, RemoteCommandPump* command_pump) {
    auto model = host_ui::AppearanceModel{.theme_mode = status_model.theme_mode};
    const auto show_result = shell.ShowAppearance(model);
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show Appearance: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }
    for (;;) {
        const auto action = shell.PollAction(RemoteAwareTimeout(portMAX_DELAY, command_pump));
        if (command_pump != nullptr && command_pump->Process()) {
            shell.LeaveAppearance();
            return true;
        }
        if (!action.has_value()) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kCloseAppearance ||
            action->type == host_ui::SystemUiActionType::kSuspendToHall) {
            shell.LeaveAppearance();
            return true;
        }
        if (action->type != host_ui::SystemUiActionType::kSetThemeMode ||
            action->value > static_cast<uint32_t>(host_ui::SystemThemeMode::kSoftIvory)) {
            ESP_LOGW(kTag, "ignored action=%u while Appearance is visible", static_cast<unsigned>(action->type));
            continue;
        }
        const auto next_mode = static_cast<host_ui::SystemThemeMode>(action->value);
        if (next_mode == status_model.theme_mode) {
            continue;
        }
        status_model.theme_mode = next_mode;
        model.theme_mode = next_mode;
        shell.ApplyTheme(next_mode);
        shell.UpdateAppearance(model);
        if (settings_store.ready() && !settings_store.Save(status_model)) {
            ESP_LOGW(kTag, "theme changed but could not be persisted");
        }
    }
}

bool RunAppManagement(host_ui::SystemShell& shell, const runtime::InstalledAppCatalog& catalog, bool launch_available,
                      const AppManagementUninstallHandler* uninstall_handler, std::optional<uint32_t>& launch_request,
                      RemoteCommandPump* command_pump, uint32_t action_app_index = host_ui::kMaxHallApps) {
    if (command_pump != nullptr && command_pump->check_store != nullptr)
        command_pump->check_store(command_pump->context);
    const bool uninstall_available = uninstall_handler != nullptr && uninstall_handler->available;
    // The menu stays on the supervisor call stack throughout uninstall/catalog
    // refresh. Keep its fixed-capacity model in PSRAM for that whole lifetime.
    auto model_storage = MakePsramObject<host_ui::AppManagementModel>();
    if (model_storage == nullptr) {
        ESP_LOGE(kTag, "failed to allocate App Management model");
        return false;
    }
    auto& model = *model_storage;
    FillAppManagementModel(model, catalog, launch_available, uninstall_available);
    model.action_app_index = action_app_index;
    if (command_pump != nullptr && command_pump->store_check_state != nullptr)
        model.store_check_state = command_pump->store_check_state(command_pump->context);
    if (command_pump != nullptr && command_pump->fill_store != nullptr)
        command_pump->fill_store(command_pump->context, model);
    if (command_pump != nullptr && command_pump->store_update_request_state != nullptr) {
        model.update_request_state = command_pump->store_update_request_state(command_pump->context);
    }
    // Store update check runs once when the page opens; the loop only watches
    // for that one-shot result so the subtitle can clear without re-checking.
    auto show_result = shell.ShowAppManagement(model);
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show App Management: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }
    for (;;) {
        const auto action = shell.PollAction(RemoteAwareTimeout(pdMS_TO_TICKS(1000), command_pump));
        if (command_pump != nullptr && command_pump->store_check_state != nullptr) {
            const uint8_t state = command_pump->store_check_state(command_pump->context);
            const auto request_state = command_pump->store_update_request_state != nullptr
                                           ? command_pump->store_update_request_state(command_pump->context)
                                           : host::StoreUpdateRequestState::kIdle;
            if (state != model.store_check_state || request_state != model.update_request_state) {
                model.store_check_state = state;
                model.update_request_state = request_state;
                if (command_pump->fill_store != nullptr) command_pump->fill_store(command_pump->context, model);
                (void)shell.ShowAppManagement(model);
            }
        }
        if (command_pump != nullptr && command_pump->Process()) {
            shell.LeaveAppManagement();
            return true;
        }
        if (!action.has_value()) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kUpdateInstalledApp && command_pump != nullptr &&
            command_pump->update_store_app != nullptr && action->app_index < catalog.count &&
            !host::StoreUpdateRequestBusy(model.update_request_state)) {
            model.update_request_state = host::StoreUpdateRequestState::kRequesting;
            command_pump->update_store_app(command_pump->context, catalog.apps[action->app_index].app_id.data());
            (void)shell.ShowAppManagement(model);
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kCloseAppManagement ||
            action->type == host_ui::SystemUiActionType::kSuspendToHall) {
            shell.LeaveAppManagement();
            return true;
        }
        if (host::StoreUpdateRequestBusy(model.update_request_state)) {
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kLaunchInstalledApp && launch_available &&
            action->app_index < catalog.count) {
            launch_request = action->app_index;
            shell.LeaveAppManagement();
            return true;
        }
        if (action->type == host_ui::SystemUiActionType::kUninstallInstalledApp) {
            if (!uninstall_available || action->app_index >= catalog.count) {
                ESP_LOGW(kTag, "ignored unavailable local uninstall request: index=%" PRIu32, action->app_index);
                continue;
            }
            if (!host_ui::BeginAppUninstall(model, action->app_index)) continue;
            show_result = shell.ShowAppManagement(model);
            if (!show_result) {
                shell.LeaveAppManagement();
                return false;
            }
            if (!uninstall_handler->Uninstall(action->app_index)) {
                ESP_LOGE(kTag, "local App uninstall failed: index=%" PRIu32, action->app_index);
                model.uninstall_state = host_ui::AppUninstallState::kFailed;
                if (!shell.ShowAppManagement(model)) {
                    shell.LeaveAppManagement();
                    return false;
                }
                continue;
            }
            shell.LeaveAppManagement();
            if (action_app_index < host_ui::kMaxHallApps) {
                return true;
            }
            FillAppManagementModel(model, catalog, launch_available, uninstall_available);
            if (command_pump != nullptr && command_pump->fill_store != nullptr)
                command_pump->fill_store(command_pump->context, model);
            show_result = shell.ShowAppManagement(model);
            if (!show_result) {
                ESP_LOGE(kTag, "failed to refresh App Management after uninstall: error=%u",
                         static_cast<unsigned>(show_result.error()));
                return false;
            }
            continue;
        }
        if (action->type == host_ui::SystemUiActionType::kFormatExternalStorage) {
            if (!uninstall_available || model.external_storage_status == host_ui::ExternalStorageStatus::kAbsent) {
                ESP_LOGW(kTag, "ignored unavailable external storage format request");
                continue;
            }
            // The format erases the metadata area synchronously (seconds on
            // NAND); the menu is torn down so no stale storage figures show.
            shell.LeaveAppManagement();
            if (!uninstall_handler->FormatExternal()) {
                ESP_LOGE(kTag, "external storage format failed");
            }
            if (action_app_index < host_ui::kMaxHallApps) {
                return true;
            }
            FillAppManagementModel(model, catalog, launch_available, uninstall_available);
            if (command_pump != nullptr && command_pump->fill_store != nullptr)
                command_pump->fill_store(command_pump->context, model);
            show_result = shell.ShowAppManagement(model);
            if (!show_result) {
                ESP_LOGE(kTag, "failed to refresh App Management after formatting: error=%u",
                         static_cast<unsigned>(show_result.error()));
                return false;
            }
            continue;
        }
        ESP_LOGW(kTag, "ignored action=%u while App Management is visible", static_cast<unsigned>(action->type));
    }
}

bool RunSystemMenu(host_ui::SystemShell& shell, device::Battery& battery, device::Wifi& wifi,
                   device::Cellular& cellular, host_ui::StatusLayerModel& status_model,
                   const runtime::InstalledAppCatalog& catalog, host_ui::SystemSettingsStore& settings_store,
                   remote_control::RemoteControlAgent& remote_control, bool launch_available,
                   const AppManagementUninstallHandler* uninstall_handler, std::optional<uint32_t>& launch_request,
                   RemoteCommandPump* command_pump, const char* effective_locale = "en") {
    RefreshNetworkStatus(status_model, wifi, cellular);
    struct MenuSnapshots {
        host_ui::RemoteControlModel current{};
        host_ui::RemoteControlModel latest{};
    };
    auto snapshots = MakePsramObject<MenuSnapshots>();
    if (!snapshots) return false;
    auto& remote_control_model = snapshots->current;
    auto& latest_remote_control = snapshots->latest;
    remote_control.CopySnapshot(remote_control_model);
    std::array<char, 32U> menu_locale{};
    std::snprintf(menu_locale.data(), menu_locale.size(), "%s", effective_locale);
    bool language_view = false;
    bool language_pending = false;
    bool language_sheet = false;
    bool language_updating = false;
    uint32_t language_selected = 0U;
    auto language_state = host_ui::LanguageDownloadState::kIdle;
    auto* language_packs = shell.language_packs();
    const auto make_model = [&]() {
        auto model = MakeSystemMenuModel(status_model, catalog, remote_control_model, menu_locale.data());
        model.language_view = language_view;
        model.language_sheet = language_sheet;
        model.language_updating = language_updating;
        model.app_updates_available =
            command_pump && command_pump->has_app_updates && command_pump->has_app_updates(command_pump->context);
        model.language_selected = language_selected;
        if (language_packs) {
            model.font_update_available = language_packs->update_available();
            model.font_current_version = language_packs->active_version();
            model.font_update_version =
                language_updating ? language_packs->offered_version() : language_packs->update_version();
            model.language_download_bytes = language_packs->download_size();
            model.language_required_bytes = language_packs->required_space();
            model.language_free_bytes = language_packs->free_space();
            model.language_progress_reader = [](void* context) {
                return static_cast<host::fonts::LanguagePacks*>(context)->progress();
            };
            model.language_progress_context = language_packs;
        }
        model.language_state = language_state;
        model.language_progress = language_packs ? language_packs->progress() : 0U;
        return model;
    };
    bool shown_app_updates =
        command_pump && command_pump->has_app_updates && command_pump->has_app_updates(command_pump->context);
    bool shown_font_updates = language_packs && language_packs->update_available();
    auto show_result = shell.ShowSystemMenu(make_model());
    if (!show_result) {
        ESP_LOGE(kTag, "failed to show System Settings: error=%u", static_cast<unsigned>(show_result.error()));
        return false;
    }

    CpuUsageSampler cpu_sampler;
    cpu_sampler.Reset();
    (void)cpu_sampler.Sample();
    int64_t next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
    for (;;) {
        const TickType_t timeout = status_model.performance_overlay_enabled
                                       ? DeadlineWaitTimeout(next_performance_sample_us)
                                       : pdMS_TO_TICKS(250U);
        const auto action = shell.PollAction(RemoteAwareTimeout(timeout, command_pump));
        const bool language_busy = language_sheet && (language_state == host_ui::LanguageDownloadState::kDownloading ||
                                                      language_state == host_ui::LanguageDownloadState::kApplying);
        if (command_pump != nullptr && command_pump->Process(language_busy)) {
            if (language_pending && language_packs) language_packs->Cancel();
            shell.LeaveSystemMenu();
            return true;
        }
        const int64_t now_us = esp_timer_get_time();
        if (status_model.performance_overlay_enabled && now_us >= next_performance_sample_us) {
            shell.UpdatePerformanceOverlay(true, cpu_sampler.Sample());
            next_performance_sample_us = now_us + kPerformanceSamplePeriodUs;
        }
        remote_control.CopySnapshot(latest_remote_control);
        if (!SameRemoteControlModel(remote_control_model, latest_remote_control)) {
            remote_control_model = latest_remote_control;
            shell.UpdateSystemMenu(make_model());
        }
        if (language_pending && language_packs) {
            using Status = host::fonts::LanguagePacks::Status;
            const auto status = language_packs->status();
            if (status == Status::kAwaitingConfirmation) {
                language_state = host_ui::LanguageDownloadState::kConfirm;
            } else if (status == Status::kChecking) {
                language_state = host_ui::LanguageDownloadState::kChecking;
            } else if (status == Status::kReady) {
                const auto& pack = host::fonts::kPacks[language_packs->selected()];
                struct SettingContext {
                    const AppManagementUninstallHandler* handler;
                    host_ui::SystemSettingsStore* settings;
                    const char* locale;
                    bool updating;
                } context{uninstall_handler, &settings_store, pack.locale, language_updating};
                language_state = host_ui::LanguageDownloadState::kApplying;
                shell.UpdateSystemMenu(make_model());
                const bool applied = language_packs->Apply(
                    [](void* opaque) {
                        const auto& context = *static_cast<SettingContext*>(opaque);
                        if (context.updating) return true;
                        if (context.handler && context.handler->set_locale)
                            return context.handler->set_locale(context.handler->context, context.locale);
                        host_ui::SystemLocaleState requested;
                        return requested.SetRequested(context.locale) && context.settings->SaveLocale(requested);
                    },
                    &context);
                language_pending = false;
                language_state =
                    applied ? host_ui::LanguageDownloadState::kIdle : host_ui::LanguageDownloadState::kFailed;
                if (applied) {
                    host_ui::SetDisplayLocale(pack.locale);
                    language_sheet = false;
                    std::snprintf(menu_locale.data(), menu_locale.size(), "%s", pack.locale);
                    if (uninstall_handler && uninstall_handler->locale_applied)
                        uninstall_handler->locale_applied(uninstall_handler->context);
                    shell.LeaveSystemMenu();
                    if (!shell.ShowSystemMenu(make_model())) return false;
                    ESP_LOGI(kTag, "language activated without reboot: %s", pack.locale);
                }
            } else if (status == Status::kCurrent) {
                language_state = host_ui::LanguageDownloadState::kCurrent;
                language_pending = false;
            } else if (status == Status::kFailed || status == Status::kCancelled || status == Status::kNoSpace) {
                language_state = status == Status::kNoSpace ? host_ui::LanguageDownloadState::kNoSpace
                                                            : host_ui::LanguageDownloadState::kFailed;
                language_pending = false;
            }
            shell.UpdateSystemMenu(make_model());
        }
        const bool app_updates =
            command_pump && command_pump->has_app_updates && command_pump->has_app_updates(command_pump->context);
        const bool font_updates = language_packs && language_packs->update_available();
        if (app_updates != shown_app_updates || font_updates != shown_font_updates) {
            shown_app_updates = app_updates;
            shown_font_updates = font_updates;
            shell.UpdateSystemMenu(make_model());
        }
        if (!action.has_value()) {
            continue;
        }
        if (language_busy && action->type != host_ui::SystemUiActionType::kNetworkStateChanged) continue;
        if (language_sheet && action->type != host_ui::SystemUiActionType::kConfirmLanguage &&
            action->type != host_ui::SystemUiActionType::kCancelLanguage &&
            action->type != host_ui::SystemUiActionType::kNetworkStateChanged)
            continue;
        switch (action->type) {
            case host_ui::SystemUiActionType::kCancelLanguage:
                if (!language_sheet || language_busy) break;
                if (language_packs) language_packs->Cancel();
                language_sheet = false;
                language_pending = false;
                language_state = host_ui::LanguageDownloadState::kIdle;
                shell.UpdateSystemMenu(make_model());
                break;
            case host_ui::SystemUiActionType::kConfirmLanguage:
                if (!language_sheet || language_state != host_ui::LanguageDownloadState::kConfirm) break;
                if (uninstall_handler && uninstall_handler->stop_for_language &&
                    !uninstall_handler->stop_for_language(uninstall_handler->context)) {
                    language_state = host_ui::LanguageDownloadState::kAppRunning;
                    language_pending = false;
                    if (language_packs) language_packs->Cancel();
                    shell.UpdateSystemMenu(make_model());
                    break;
                }
                if (language_packs && language_packs->Confirm()) {
                    language_pending = true;
                    language_state = host_ui::LanguageDownloadState::kDownloading;
                } else {
                    language_pending = false;
                    language_state =
                        language_packs && language_packs->status() == host::fonts::LanguagePacks::Status::kNoSpace
                            ? host_ui::LanguageDownloadState::kNoSpace
                            : host_ui::LanguageDownloadState::kFailed;
                }
                shell.UpdateSystemMenu(make_model());
                break;
            case host_ui::SystemUiActionType::kCloseSystemMenu:
                if (language_view) {
                    if (language_pending && language_packs) language_packs->Cancel();
                    language_view = false;
                    language_pending = false;
                    language_state = host_ui::LanguageDownloadState::kIdle;
                    shell.LeaveSystemMenu();
                    if (!shell.ShowSystemMenu(make_model())) return false;
                    break;
                }
                [[fallthrough]];
            case host_ui::SystemUiActionType::kSuspendToHall:
                if (language_pending && language_packs) language_packs->Cancel();
                shell.LeaveSystemMenu();
                return true;
            case host_ui::SystemUiActionType::kUpdateLanguageFont:
                if (!language_view || language_pending || !language_packs || !language_packs->update_available()) break;
                language_updating = true;
                language_sheet = true;
                if (language_packs->StartUpdate()) {
                    language_selected = language_packs->selected();
                    language_pending = true;
                    language_state = host_ui::LanguageDownloadState::kChecking;
                } else
                    language_state = host_ui::LanguageDownloadState::kFailed;
                shell.UpdateSystemMenu(make_model());
                break;
            case host_ui::SystemUiActionType::kSelectLanguage:
                if (!language_view || language_pending || action->value >= host::fonts::kPacks.size()) break;
                if (std::string_view(menu_locale.data()) == host::fonts::kPacks[action->value].locale) break;
                language_updating = false;
                language_selected = action->value;
                language_sheet = true;
                if (language_packs && language_packs->Start(action->value)) {
                    language_pending = true;
                    language_state = host_ui::LanguageDownloadState::kChecking;
                } else
                    language_state = host_ui::LanguageDownloadState::kFailed;
                shell.UpdateSystemMenu(make_model());
                break;
            case host_ui::SystemUiActionType::kNetworkStateChanged:
                RefreshNetworkStatus(status_model, wifi, cellular);
                shell.UpdateSystemMenu(make_model());
                break;
            case host_ui::SystemUiActionType::kSelectSystemMenuItem:
                if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kLanguage)) {
                    language_view = true;
                    language_state = host_ui::LanguageDownloadState::kIdle;
                    shell.LeaveSystemMenu();
                    if (!shell.ShowSystemMenu(make_model())) return false;
                } else if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kCellular)) {
                    if (!cellular.Snapshot().available) break;
                    shell.LeaveSystemMenu();
                    if (!RunStatusLayer(shell, nullptr, battery, wifi, cellular, status_model, catalog, settings_store,
                                        command_pump, remote_control, action->timestamp_us, true))
                        return false;
                    if (command_pump != nullptr && command_pump->unwind_requested) return true;
                    RefreshNetworkStatus(status_model, wifi, cellular);
                    show_result = shell.ShowSystemMenu(make_model());
                    if (!show_result) return false;
                } else if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kWifi)) {
                    shell.LeaveSystemMenu();
                    if (!RunWifiSettings(shell, wifi, cellular, status_model, command_pump)) {
                        return false;
                    }
                    if (command_pump != nullptr && command_pump->unwind_requested) {
                        return true;
                    }
                    RefreshNetworkStatus(status_model, wifi, cellular);
                    show_result = shell.ShowSystemMenu(make_model());
                    if (!show_result) {
                        ESP_LOGE(kTag, "failed to restore System Settings after Wi-Fi: error=%u",
                                 static_cast<unsigned>(show_result.error()));
                        return false;
                    }
                } else if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kRemoteControl)) {
                    shell.LeaveSystemMenu();
                    if (!RunRemoteControlSettings(shell, settings_store, remote_control, remote_control_model,
                                                  command_pump)) {
                        return false;
                    }
                    if (command_pump != nullptr && command_pump->unwind_requested) {
                        return true;
                    }
                    RefreshNetworkStatus(status_model, wifi, cellular);
                    remote_control.CopySnapshot(remote_control_model);
                    show_result = shell.ShowSystemMenu(make_model());
                    if (!show_result) {
                        ESP_LOGE(kTag, "failed to restore System Settings after Remote Control: error=%u",
                                 static_cast<unsigned>(show_result.error()));
                        return false;
                    }
                } else if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kPowerManagement)) {
                    if (status_model.idle_power_action == device::IdlePowerAction::kDisabled) break;
                    shell.LeaveSystemMenu();
                    if (!RunPowerManagement(shell, status_model, settings_store, command_pump)) {
                        return false;
                    }
                    if (command_pump != nullptr && command_pump->unwind_requested) {
                        return true;
                    }
                    show_result = shell.ShowSystemMenu(make_model());
                    if (!show_result) {
                        ESP_LOGE(kTag, "failed to restore System Settings after Power Management: error=%u",
                                 static_cast<unsigned>(show_result.error()));
                        return false;
                    }
                } else if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kAppearance)) {
                    shell.LeaveSystemMenu();
                    if (!RunAppearance(shell, status_model, settings_store, command_pump)) {
                        return false;
                    }
                    if (command_pump != nullptr && command_pump->unwind_requested) {
                        return true;
                    }
                    show_result = shell.ShowSystemMenu(make_model());
                    if (!show_result) {
                        ESP_LOGE(kTag, "failed to restore System Settings after Appearance: error=%u",
                                 static_cast<unsigned>(show_result.error()));
                        return false;
                    }
                } else if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kSystemInformation)) {
                    shell.LeaveSystemMenu();
                    if (!RunSystemInformation(shell, remote_control, command_pump)) {
                        return false;
                    }
                    if (command_pump != nullptr && command_pump->unwind_requested) {
                        return true;
                    }
                    RefreshNetworkStatus(status_model, wifi, cellular);
                    show_result = shell.ShowSystemMenu(make_model());
                    if (!show_result) {
                        ESP_LOGE(kTag, "failed to restore System Settings after System Information: error=%u",
                                 static_cast<unsigned>(show_result.error()));
                        return false;
                    }
                } else if (action->value == static_cast<uint32_t>(host_ui::SystemMenuItem::kManageApps)) {
                    shell.LeaveSystemMenu();
                    if (!RunAppManagement(shell, catalog, launch_available, uninstall_handler, launch_request,
                                          command_pump)) {
                        return false;
                    }
                    if (command_pump != nullptr && command_pump->unwind_requested) {
                        return true;
                    }
                    if (launch_request.has_value()) {
                        return true;
                    }
                    RefreshNetworkStatus(status_model, wifi, cellular);
                    show_result = shell.ShowSystemMenu(make_model());
                    if (!show_result) {
                        ESP_LOGE(kTag, "failed to restore System Settings after App Management: error=%u",
                                 static_cast<unsigned>(show_result.error()));
                        return false;
                    }
                } else {
                    ESP_LOGI(kTag, "System Settings selected item=%" PRIu32 " (service not connected yet)",
                             action->value);
                }
                break;
            case host_ui::SystemUiActionType::kOpenStatusLayer:
                if (language_pending && language_packs) language_packs->Cancel();
                language_pending = false;
                shell.LeaveSystemMenu();
                if (!RunStatusLayer(shell, nullptr, battery, wifi, cellular, status_model, catalog, settings_store,
                                    command_pump, remote_control, action->timestamp_us)) {
                    return false;
                }
                if (command_pump != nullptr && command_pump->unwind_requested) {
                    return true;
                }
                RefreshNetworkStatus(status_model, wifi, cellular);
                show_result = shell.ShowSystemMenu(make_model());
                if (!show_result) {
                    ESP_LOGE(kTag, "failed to restore System Settings after status layer: error=%u",
                             static_cast<unsigned>(show_result.error()));
                    return false;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                break;
            default:
                ESP_LOGW(kTag, "ignored action=%u while System Settings is visible",
                         static_cast<unsigned>(action->type));
                break;
        }
    }
}

void RunUnavailableHall(host_ui::SystemShell& shell, host::network::Network& network, device::Battery& battery,
                        device::Wifi& wifi, device::Cellular& cellular, device::Power& power,
                        HostPowerStateMachine& power_state, const runtime::InstalledAppCatalog& catalog,
                        host_ui::HallStatus status, uint32_t detail, host_ui::StatusLayerModel& status_model,
                        host_ui::SystemSettingsStore& settings_store,
                        remote_control::RemoteControlAgent& remote_control) {
    struct ReadLifetime final {
        host_ui::SystemShell& shell;
        ~ReadLifetime() { shell.PauseHallCoverLoading(); }
    } read_lifetime{shell};
    auto hall_model = MakePsramObject<host_ui::HallModel>();
    if (!hall_model) {
        ESP_LOGE(kTag, "failed to allocate Hall model");
        return;
    }
    RemoteCommandPump power_pump{
        .poll = [](void* context) { return static_cast<host_ui::SystemShell*>(context)->PowerTransitionRequested(); },
        .context = &shell,
    };
    CpuUsageSampler cpu_sampler;
    cpu_sampler.Reset();
    (void)cpu_sampler.Sample();
    int64_t next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
    for (;;) {
        if (shell.PowerOffRequested()) {
            if (FirmwareUpdateInProgress(remote_control.Snapshot().firmware_update_state)) {
                (void)shell.ConsumePowerOffRequested();
                shell.NotifyPowerCycleCompleted();
                ESP_LOGW(kTag, "power off ignored while firmware update is in progress");
            } else {
                host_power::RunBasicShutdown(shell, power, power_state, remote_control);
            }
        }
        if (shell.PowerButtonPressed()) {
            if (FirmwareUpdateInProgress(remote_control.Snapshot().firmware_update_state)) {
                (void)shell.ConsumePowerButtonPressed();
                shell.NotifyPowerCycleCompleted();
                ESP_LOGW(kTag, "power button ignored while firmware update is in progress");
            } else {
                host_power::RunBasicPowerCycle(shell, status_model, power, power_state, &remote_control);
            }
            power_pump.unwind_requested = false;
        }
        if (shell.PowerLongPressPending()) {
            (void)shell.ConsumePowerLongPress();
            RunPowerMenuWithoutApp(shell, power, power_state, remote_control);
        }
        if (FirmwareUpdateInProgress(remote_control.Snapshot().firmware_update_state)) {
            (void)RunFirmwareUpdate(shell, remote_control, &power_pump);
            power_pump.unwind_requested = false;
        }
        const device::WifiSnapshot wifi_snapshot = wifi.Snapshot();
        RefreshNetworkStatus(status_model, wifi_snapshot, cellular);
        const device::BatterySnapshot battery_snapshot = battery.Snapshot();
        const host_ui::RemoteControlModel remote_control_snapshot = remote_control.Snapshot();
        const bool firmware_update_available = remote_control_snapshot.firmware_update_available;
        FillHallModel(*hall_model, catalog, network, battery_snapshot, status, nullptr, detail, false, std::nullopt,
                      nullptr, 0U, firmware_update_available);
        if (!ShowHall(shell, *hall_model)) {
            return;
        }
        shell.UpdatePerformanceOverlay(status_model.performance_overlay_enabled, host_ui::CpuUsageSample{});
        int64_t next_hall_status_sample_us = esp_timer_get_time() + kHallStatusSamplePeriodUs;
        for (;;) {
            const TickType_t timeout = DeadlineWaitTimeout(
                status_model.performance_overlay_enabled ? next_performance_sample_us : next_hall_status_sample_us);
            const auto action = shell.PollAction(timeout);
            if (shell.PowerOffRequested()) {
                break;
            }
            if (shell.PowerButtonPressed()) {
                host_power::RunBasicPowerCycle(shell, status_model, power, power_state, &remote_control);
                power_pump.unwind_requested = false;
                break;
            }
            if (shell.PowerLongPressPending()) {
                (void)shell.ConsumePowerLongPress();
                RunPowerMenuWithoutApp(shell, power, power_state, remote_control);
                break;
            }
            const int64_t now_us = esp_timer_get_time();
            if (status_model.performance_overlay_enabled && now_us >= next_performance_sample_us) {
                shell.UpdatePerformanceOverlay(true, cpu_sampler.Sample());
                next_performance_sample_us = now_us + kPerformanceSamplePeriodUs;
            }
            if (now_us >= next_hall_status_sample_us) {
                shell.UpdateHallStatusBar(MakeHallStatusBarModel(network, battery.Snapshot()));
                next_hall_status_sample_us = now_us + kHallStatusSamplePeriodUs;
            }
            const host_ui::RemoteControlModel latest_remote_control = remote_control.Snapshot();
            if (FirmwareUpdateInProgress(latest_remote_control.firmware_update_state) ||
                latest_remote_control.firmware_update_available != firmware_update_available) {
                break;
            }
            if (!action.has_value()) {
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kNetworkStateChanged) {
                const device::WifiSnapshot refreshed_wifi = wifi.Snapshot();
                RefreshNetworkStatus(status_model, refreshed_wifi, cellular);
                shell.UpdateHallStatusBar(MakeHallStatusBarModel(network, battery.Snapshot()));
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kBatteryStateChanged) {
                shell.UpdateHallStatusBar(MakeHallStatusBarModel(network, battery.Snapshot()));
                next_hall_status_sample_us = esp_timer_get_time() + kHallStatusSamplePeriodUs;
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kTimeStateChanged) {
                shell.UpdateHallStatusBar(MakeHallStatusBarModel(network, battery.Snapshot()));
                next_hall_status_sample_us = esp_timer_get_time() + kHallStatusSamplePeriodUs;
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kOpenWifiSettings) {
                (void)RunWifiSettings(shell, wifi, cellular, status_model, &power_pump);
                if (power_pump.unwind_requested) {
                    power_pump.unwind_requested = false;
                    break;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                break;
            }
            if (action->type == host_ui::SystemUiActionType::kOpenSystemMenu) {
                std::optional<uint32_t> launch_request;
                (void)RunSystemMenu(shell, battery, wifi, cellular, status_model, catalog, settings_store,
                                    remote_control, false, nullptr, launch_request, &power_pump);
                if (power_pump.unwind_requested) {
                    power_pump.unwind_requested = false;
                    break;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                break;
            }
            if (action->type == host_ui::SystemUiActionType::kOpenFirmwareUpdate) {
                (void)RunFirmwareUpdate(shell, remote_control, &power_pump);
                if (power_pump.unwind_requested) {
                    power_pump.unwind_requested = false;
                    break;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                break;
            }
            if (action->type != host_ui::SystemUiActionType::kOpenStatusLayer) {
                ESP_LOGW(kTag, "ignored action=%u while App launch is unavailable",
                         static_cast<unsigned>(action->type));
                continue;
            }
            (void)RunStatusLayer(shell, nullptr, battery, wifi, cellular, status_model, catalog, settings_store,
                                 &power_pump, remote_control, action->timestamp_us);
            if (power_pump.unwind_requested) {
                power_pump.unwind_requested = false;
                break;
            }
            cpu_sampler.Reset();
            (void)cpu_sampler.Sample();
            next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
            break;
        }
    }
}

class ActiveHost final {
   public:
    ActiveHost(runtime::InstalledAppCatalog&& catalog, runtime::AppStore& app_store, runtime::AppRuntime& runtime,
               device::DeviceServices& devices, host_ui::SystemShell& shell, device::Battery& battery,
               host::network::Network& network, device::Power& power, HostPowerStateMachine& power_state,
               host_ui::StatusLayerModel& status_model, host_ui::SystemSettingsStore& settings_store,
               control::ControlDispatcher& controls, remote_control::RemoteControlAgent& remote_control,
               std::string_view effective_locale)
        : catalog_(std::move(catalog)),
          app_store_(app_store),
          app_controller_(runtime),
          devices_(devices),
          shell_(shell),
          battery_(battery),
          network_(network),
          wifi_(network.WifiControl()),
          cellular_(network.CellularControl()),
          power_(power),
          power_state_(power_state),
          status_model_(status_model),
          settings_store_(settings_store),
          controls_(controls),
          remote_control_(remote_control),
          app_runtime_(runtime),
          hall_status_(catalog_.count == 0U ? host_ui::HallStatus::kNoApps : host_ui::HallStatus::kReady) {
        std::snprintf(effective_locale_.data(), effective_locale_.size(), "%.*s",
                      static_cast<int>(effective_locale.size()), effective_locale.data());
        UpdateControlCatalog(controls_, catalog_);
        controls_.UpdateAppLifecycle(nullptr, "not_running");
    }

    [[nodiscard]] bool Valid() const { return app_controller_.valid(); }

    ~ActiveHost() { shell_.PauseHallCoverLoading(); }

    [[nodiscard]] const runtime::InstalledAppCatalog& catalog() const { return catalog_; }

    [[gnu::noinline]] void Run() {
        for (;;) {
            if (shell_.PowerOffRequested()) {
                if (ReadFirmwareUpdate(remote_control_).in_progress) {
                    (void)shell_.ConsumePowerOffRequested();
                    shell_.NotifyPowerCycleCompleted();
                    ESP_LOGW(kTag, "power off ignored while firmware update is in progress");
                } else {
                    RunShutdown();
                }
                continue;
            }
            if (shell_.PowerButtonPressed()) {
                RunPowerCycle();
                continue;
            }
            if (shell_.PowerLongPressPending()) {
                (void)shell_.ConsumePowerLongPress();
                RunPowerMenu();
                continue;
            }
            switch (state_) {
                case State::kHall:
                    if (!RunHall()) {
                        return;
                    }
                    break;
                case State::kForeground:
                    RunForeground();
                    break;
            }
        }
    }

   private:
    enum class State { kHall, kForeground };

    [[nodiscard]] bool CanLaunch() const {
        const AppLifecycleState lifecycle = app_controller_.state();
        return staged_install_token_ == 0U && catalog_.count != 0U &&
               (lifecycle == AppLifecycleState::kNotRunning || lifecycle == AppLifecycleState::kSuspended);
    }

    // Snapshot scratch must be released before entering the nested LVGL render path.
    [[gnu::noinline]] void PrepareCurrentHall() {
        const device::WifiSnapshot wifi_snapshot = wifi_.Snapshot();
        RefreshNetworkStatus(status_model_, wifi_snapshot, cellular_);
        const host_ui::RemoteControlModel remote_control_snapshot = remote_control_.Snapshot();
        hall_firmware_update_available_ = remote_control_snapshot.firmware_update_available;
        controls_.CopyInstallActivity(hall_install_activity_);
        FillHallModel(hall_model_, catalog_, network_, battery_.Snapshot(), hall_status_, outcome_, hall_detail_,
                      CanLaunch(), suspended_index_, &suspended_snapshot_, hall_transition_trigger_us_,
                      hall_firmware_update_available_, &hall_install_activity_);
    }

    [[nodiscard]] bool ShowCurrentHall() {
        const int64_t model_started_us = esp_timer_get_time();
        PrepareCurrentHall();
        const int64_t model_ready_us = esp_timer_get_time();
        micropixel_check_heap("before Hall render");
        if (!ShowHall(shell_, hall_model_)) {
            return false;
        }
        micropixel_check_heap("after Hall render");
        if (hall_transition_trigger_us_ != 0U) {
            ESP_LOGI(kTag, "Hall restore timing: model=%" PRIi64 " us render=%" PRIi64 " us",
                     model_ready_us - model_started_us, esp_timer_get_time() - model_ready_us);
        }
        hall_transition_trigger_us_ = 0U;
        shell_.UpdatePerformanceOverlay(status_model_.performance_overlay_enabled, host_ui::CpuUsageSample{});
        if (!ready_logged_) {
            ESP_LOGI(kTag, "System Shell ready: App Hall rendered with apps=%" PRIu32, catalog_.count);
            ready_logged_ = true;
        }
        return true;
    }

    [[nodiscard]] bool CaptureRemoteScreen(const char* capture_id, control::HostResult& result) {
        if (result.artifact_count >= result.artifacts.size()) {
            return false;
        }
        auto capture_result = shell_.CaptureScreenJpeg();
        if (!capture_result || !capture_result->valid()) {
            ESP_LOGW(kTag, "Remote Control screen capture failed: error=%u",
                     capture_result ? 0U : static_cast<unsigned>(capture_result.error()));
            return false;
        }
        host_ui::ScreenCapture capture = std::move(*capture_result);
        auto& artifact = result.artifacts[result.artifact_count++];
        std::snprintf(artifact.capture_id.data(), artifact.capture_id.size(), "%s",
                      capture_id != nullptr ? capture_id : "screen");
        artifact.size = capture.size();
        artifact.width = capture.width();
        artifact.height = capture.height();
        artifact.release = capture.releaser();
        artifact.data = capture.Detach();
        ESP_LOGI(kTag, "Remote Control screen captured: bytes=%zu dimensions=%" PRIu32 "x%" PRIu32, artifact.size,
                 artifact.width, artifact.height);
        return artifact.data != nullptr;
    }

    [[nodiscard]] std::optional<uint32_t> FindApp(const char* app_id) const {
        if (app_id == nullptr || app_id[0] == '\0') {
            return std::nullopt;
        }
        for (uint32_t index = 0U; index < catalog_.count; ++index) {
            if (std::strcmp(catalog_.apps[index].app_id.data(), app_id) == 0) {
                return index;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] bool SyncHallInstallActivity() {
        control::InstallActivity current{};
        controls_.CopyInstallActivity(current);
        if (current.generation == hall_install_activity_.generation) {
            return true;
        }
        const bool structural_change = current.active != hall_install_activity_.active ||
                                       current.error != hall_install_activity_.error ||
                                       current.source != hall_install_activity_.source ||
                                       std::strcmp(current.app_id.data(), hall_install_activity_.app_id.data()) != 0;
        hall_install_activity_ = current;
        if (structural_change) {
            return ShowCurrentHall();
        }
        if (!current.active) {
            return true;
        }
        for (uint32_t index = 0U; index < hall_model_.app_count; ++index) {
            if (hall_model_.apps[index].app_id != nullptr &&
                std::strcmp(hall_model_.apps[index].app_id, current.app_id.data()) == 0) {
                shell_.UpdateHallInstallProgress(index, current.progress_percent);
                break;
            }
        }
        return true;
    }

    [[nodiscard]] bool StopForLanguage() {
        if (app_controller_.state() == AppLifecycleState::kNotRunning) return true;
        auto result = StopApp(app_controller_);
        if (!result) return false;
        controls_.UpdateAppLifecycle(nullptr, "not_running");
        suspended_index_.reset();
        outcome_ = nullptr;
        shell_.ReleaseGuestSnapshot();
        suspended_snapshot_ = {};
        hall_status_ = host_ui::HallStatus::kReady;
        hall_detail_ = 0U;
        return true;
    }

    [[nodiscard]] bool SetLanguage(const char* tag) {
        if (app_controller_.state() != AppLifecycleState::kNotRunning) return false;
        host_ui::SystemLocaleState requested;
        if (!requested.SetRequested(tag) || !app_runtime_.SetEffectiveLocale(tag)) return false;
        if (!settings_store_.SaveLocale(requested)) {
            (void)app_runtime_.SetEffectiveLocale(effective_locale_.data());
            return false;
        }
        std::snprintf(effective_locale_.data(), effective_locale_.size(), "%s", tag);
        host_ui::SetDisplayLocale(tag);
        return true;
    }

    [[nodiscard]] bool ReloadAppCatalog() {
        // Preserve the active catalog if scanning fails without placing the
        // 3456-byte replacement catalog on the Host supervisor stack.
        auto reloaded_catalog = MakePsramObject<runtime::InstalledAppCatalog>();
        if (reloaded_catalog == nullptr ||
            !runtime::ScanInstalledApps(app_store_, *reloaded_catalog, effective_locale_.data())) {
            return false;
        }
        shell_.PauseHallCoverLoading();
        catalog_ = std::move(*reloaded_catalog);
        UpdateControlCatalog(controls_, catalog_);
        RefreshStatusMetrics(status_model_, catalog_, battery_);
        hall_status_ = catalog_.count == 0U ? host_ui::HallStatus::kNoApps : host_ui::HallStatus::kReady;
        hall_detail_ = 0U;
        outcome_ = nullptr;
        return true;
    }

    [[nodiscard]] bool UninstallInstalledApp(uint32_t app_index) {
        if (app_controller_.state() != AppLifecycleState::kNotRunning || app_index >= catalog_.count) {
            return false;
        }
        const auto app_id = catalog_.apps[app_index].app_id;
        ESP_LOGI(kTag, "uninstalling App from System Settings: index=%" PRIu32 " app=%s", app_index, app_id.data());
        shell_.PauseHallCoverLoading();
        const auto uninstall_result = app_store_.UninstallApp(app_id.data());
        if (!uninstall_result) {
            ESP_LOGE(kTag, "System Settings App uninstall failed: app=%s error=%s", app_id.data(),
                     AppStoreErrorText(uninstall_result.error()));
            return false;
        }
        if (!ReloadAppCatalog()) {
            ESP_LOGE(kTag, "App catalog refresh failed after uninstalling app=%s", app_id.data());
            return false;
        }
        ESP_LOGI(kTag, "System Settings App uninstall completed: app=%s", app_id.data());
        return true;
    }

    [[nodiscard]] bool FormatExternalStorage() {
        if (app_controller_.state() != AppLifecycleState::kNotRunning) {
            return false;
        }
        ESP_LOGW(kTag, "formatting external App storage from System Settings");
        // Stop source reads before erasing the external Catalog.
        shell_.PauseHallCoverLoading();
        const auto format_result = app_store_.FormatExternalStore();
        if (!format_result) {
            ESP_LOGE(kTag, "System Settings external storage format failed: error=%s",
                     AppStoreErrorText(format_result.error()));
        }
        if (!ReloadAppCatalog()) {
            ESP_LOGE(kTag, "App catalog refresh failed after formatting external storage");
            return false;
        }
        if (format_result) {
            ESP_LOGI(kTag, "external App storage formatted and mounted empty");
        }
        return format_result.has_value();
    }

    void SubmitRemoteResult(control::HostResult& result, bool ok, const char* message) {
        result.ok = ok;
        std::snprintf(result.message.data(), result.message.size(), "%s", message != nullptr ? message : "");
        if (!controls_.SubmitHostResult(result)) {
            ESP_LOGW(kTag, "Remote Control result queue is full: command=%.16s", result.command_id.data());
        }
    }

    void FinishPendingStart(bool ok, const char* message, const runtime::AppRunOutcome* outcome = nullptr) {
        if (!pending_start_active_) {
            return;
        }
        if (outcome != nullptr && outcome->completion == runtime::AppCompletion::kFailed) {
            AddAppDiagnostic(pending_start_result_, *outcome);
        }
        SubmitRemoteResult(pending_start_result_, ok, message);
        pending_start_result_ = {};
        pending_start_deadline_ticks_ = 0U;
        pending_start_active_ = false;
    }

    void ReportAppFailure(const runtime::AppRunOutcome& outcome) {
        control::HostResult event{};
        AddAppDiagnostic(event, outcome);
        controls_.UpdateLastAppDiagnostic(event.diagnostic);
        if (!controls_.SubmitHostResult(event)) {
            ESP_LOGW(kTag, "Remote Control App failure queue is full: app=%s", outcome.app_id.data());
        }
    }

    struct RemoteInputSequenceState final {
        control::HostCommand command{};
        control::HostResult result{};
        std::array<device::TouchSample, control::kMaxSequenceOperations> active_touches{};
        std::array<device::KeySample, control::kMaxSequenceOperations> active_keys{};
        size_t active_touch_count{};
        size_t active_key_count{};
        uint32_t next_operation{};
        TickType_t operation_ready_ticks{};
        bool delay_armed{};
        bool active{};
    };

    [[nodiscard]] RemoteInputSequenceState& RemoteInputSequence() { return remote_input_sequence_; }

    static bool TickReached(TickType_t now, TickType_t deadline) { return static_cast<int32_t>(now - deadline) >= 0; }

    void FinishRemoteInputSequence(bool ok, const char* message) {
        auto& state = RemoteInputSequence();
        bool cleanup_ok = true;
        for (size_t index = 0U; index < state.active_touch_count; ++index) {
            device::TouchSample cancel = state.active_touches[index];
            cancel.timestamp_us = static_cast<uint64_t>(esp_timer_get_time());
            cancel.pressure_per_mille = 0U;
            cancel.phase = device::TouchPhase::kCancel;
            cleanup_ok = devices_.input().InjectTouch(cancel) && cleanup_ok;
        }
        for (size_t index = 0U; index < state.active_key_count; ++index) {
            device::KeySample cancel = state.active_keys[index];
            cancel.timestamp_us = static_cast<uint64_t>(esp_timer_get_time());
            cancel.phase = device::KeyPhase::kCancel;
            cancel.repeat_count = 0U;
            cleanup_ok = devices_.input().InjectKey(cancel) && cleanup_ok;
        }
        SubmitRemoteResult(state.result, ok && cleanup_ok, ok && !cleanup_ok ? "sequence_failed" : message);
        state.active = false;
    }

    void BeginRemoteInputSequence(const control::HostCommand& command) {
        auto& state = RemoteInputSequence();
        // Reconstruct in place: aggregate assignment materializes the whole sequence on the stack.
        std::destroy_at(&state);
        std::construct_at(&state);
        state.command = command;
        state.result.command_id = command.command_id;
        state.result.source = command.source;
        state.active = true;
    }

    void ContinueRemoteInputSequence() {
        auto& state = RemoteInputSequence();
        if (!state.active) {
            return;
        }
        const TickType_t now = xTaskGetTickCount();
        if (state.command.deadline_ticks != 0U && TickReached(now, state.command.deadline_ticks)) {
            FinishRemoteInputSequence(false, "command_expired");
            return;
        }
        if (state.next_operation >= state.command.operation_count) {
            FinishRemoteInputSequence(true, "sequence_completed");
            return;
        }

        const auto& operation = state.command.operations[state.next_operation];
        if (!state.delay_armed) {
            state.operation_ready_ticks = now + pdMS_TO_TICKS(operation.delay_ms);
            state.delay_armed = true;
        }
        if (!TickReached(now, state.operation_ready_ticks)) {
            return;
        }
        state.delay_armed = false;

        if (operation.type == control::SequenceOperationType::kTouch) {
            device::TouchSample sample = operation.touch;
            sample.timestamp_us = static_cast<uint64_t>(esp_timer_get_time());
            if (!devices_.input().InjectTouch(sample)) {
                FinishRemoteInputSequence(false, "sequence_failed");
                return;
            }
            auto active =
                std::find_if(state.active_touches.begin(), state.active_touches.begin() + state.active_touch_count,
                             [&](const device::TouchSample& candidate) { return candidate.id == sample.id; });
            if (sample.phase == device::TouchPhase::kDown || sample.phase == device::TouchPhase::kMove) {
                if (active != state.active_touches.begin() + state.active_touch_count) {
                    *active = sample;
                } else if (sample.phase == device::TouchPhase::kDown &&
                           state.active_touch_count < state.active_touches.size()) {
                    state.active_touches[state.active_touch_count++] = sample;
                }
            } else if (active != state.active_touches.begin() + state.active_touch_count) {
                std::move(active + 1, state.active_touches.begin() + state.active_touch_count, active);
                state.active_touches[--state.active_touch_count] = {};
            }
        } else if (operation.type == control::SequenceOperationType::kKey) {
            device::KeySample sample = operation.key;
            sample.timestamp_us = static_cast<uint64_t>(esp_timer_get_time());
            if (!devices_.input().InjectKey(sample)) {
                FinishRemoteInputSequence(false, "sequence_failed");
                return;
            }
            auto active =
                std::find_if(state.active_keys.begin(), state.active_keys.begin() + state.active_key_count,
                             [&](const device::KeySample& candidate) { return candidate.code == sample.code; });
            if (sample.phase == device::KeyPhase::kDown || sample.phase == device::KeyPhase::kRepeat) {
                if (active != state.active_keys.begin() + state.active_key_count) {
                    *active = sample;
                } else if (sample.phase == device::KeyPhase::kDown &&
                           state.active_key_count < state.active_keys.size()) {
                    state.active_keys[state.active_key_count++] = sample;
                }
            } else if (active != state.active_keys.begin() + state.active_key_count) {
                std::move(active + 1, state.active_keys.begin() + state.active_key_count, active);
                state.active_keys[--state.active_key_count] = {};
            }
        } else if (!CaptureRemoteScreen(operation.capture_id.data(), state.result)) {
            FinishRemoteInputSequence(false, "sequence_failed");
            return;
        }
        ++state.next_operation;
    }

    // Returns true when the command changed the outer Hall/Foreground state
    // and the current loop must yield to the state machine.
    [[nodiscard]] const char* CommitInstallPackage(const control::HostCommand& command, bool& changed_out) {
        const auto environment = runtime::AppEnvironment(devices_);
        const runtime::AppInstallRequest request{
            .data = command.package_data,
            .size = command.package_size,
            .expected_app_id = command.app_id.data(),
            .expected_sha256 = command.package_sha256,
            .environment = &environment,
            .expected_version = command.store_verified ? command.store_version.data() : nullptr,
        };
        auto install_result = app_store_.Install(request, effective_locale_.data());
        staged_install_token_ = 0U;
        heap_caps_free(command.package_data);
        if (!install_result) {
            return AppStoreErrorText(install_result.error());
        }
        changed_out = install_result->changed;
        return nullptr;
    }

    [[nodiscard]] bool ProcessInstallCommand(const control::HostCommand& command) {
        auto& result = remote_result_workspace_;
        result = {};
        result.command_id = command.command_id;
        result.source = command.source;
        if (command.deadline_ticks != 0U && static_cast<int32_t>(xTaskGetTickCount() - command.deadline_ticks) >= 0) {
            heap_caps_free(command.package_data);
            controls_.EndInstallActivity(command.source, command.command_id.data(), "command_expired");
            SubmitRemoteResult(result, false, "command_expired");
            return false;
        }
        if (app_controller_.state() != AppLifecycleState::kNotRunning) {
            heap_caps_free(command.package_data);
            controls_.EndInstallActivity(command.source, command.command_id.data(), "stop_active_app_before_install");
            SubmitRemoteResult(result, false, "stop_active_app_before_install");
            return false;
        }
        if (command.automatic) {
            const auto current = FindApp(command.app_id.data());
            if (!command.store_verified || shell_.UserIdleMs() < 30000U || !current ||
                catalog_.apps[*current].sha256 != command.baseline_sha256 || controls_.CopyStoreSnapshot().busy ||
                !micropixel_app_same_major_update(catalog_.apps[*current].version.data(),
                                                  command.store_version.data())) {
                heap_caps_free(command.package_data);
                controls_.EndInstallActivity(command.source, command.command_id.data(),
                                             "automatic_install_state_changed");
                SubmitRemoteResult(result, false, "automatic_install_state_changed");
                return false;
            }
        }
        control::InstallActivity activity{};
        controls_.CopyInstallActivity(activity);
        if (command.package_data == nullptr &&
            (!activity.active || command.install_token == 0U || command.install_token != staged_install_token_ ||
             command.install_token != activity.install_token || command.source != activity.source ||
             command.command_id != activity.command_id || command.app_id != activity.app_id ||
             command.package_size != activity.package_size || command.package_sha256 != activity.package_sha256 ||
             activity.received_bytes != activity.package_size ||
             activity.preflight != control::InstallPreflight::kReady)) {
            SubmitRemoteResult(result, false, "install_cancelled");
            return false;
        }
        shell_.PauseHallCoverLoading();
        bool changed = false;
        if (const char* install_error = CommitInstallPackage(command, changed); install_error != nullptr) {
            shell_.ResumeHallCoverLoading();
            controls_.EndInstallActivity(command.source, command.command_id.data(), install_error);
            SubmitRemoteResult(result, false, install_error);
            return false;
        }
        if (!ReloadAppCatalog()) {
            controls_.EndInstallActivity(command.source, command.command_id.data(), "catalog_refresh_failed");
            shell_.ResumeHallCoverLoading();
            SubmitRemoteResult(result, false, "catalog_refresh_failed");
            return false;
        }
        controls_.UpdateInstallProgress(command.source, command.command_id.data(), 100U);
        controls_.EndInstallActivity(command.source, command.command_id.data());
        SubmitRemoteResult(result, true, changed ? "app_installed" : "already_installed");
        return true;
    }

    [[nodiscard]] bool ProcessRemoteCommand(const control::HostCommand& command) {
        if (command.type == control::HostCommandType::kInstallApp) {
            return ProcessInstallCommand(command);
        }
        // Remote commands are consumed exclusively by the Host supervisor
        // task. Reuse bounded workspaces instead of placing the protocol's
        // largest fixed-capacity objects on app_main's Host stack.
        auto& result = remote_result_workspace_;
        result = {};
        result.command_id = command.command_id;
        result.source = command.source;
        const auto deadline_reached = [&]() {
            return command.deadline_ticks != 0U &&
                   static_cast<int32_t>(xTaskGetTickCount() - command.deadline_ticks) >= 0;
        };
        if (deadline_reached()) {
            if (command.type == control::HostCommandType::kInstallApp) {
                heap_caps_free(command.package_data);
                controls_.EndInstallActivity(command.source, command.command_id.data());
            }
            SubmitRemoteResult(result, false, "command_expired");
            return false;
        }
        switch (command.type) {
            case control::HostCommandType::kCaptureScreen:
                if (CaptureRemoteScreen("screen", result)) {
                    SubmitRemoteResult(result, true, "screen_captured");
                } else {
                    SubmitRemoteResult(result, false, "screen_capture_failed");
                }
                return false;
            case control::HostCommandType::kInputSequence:
                BeginRemoteInputSequence(command);
                ContinueRemoteInputSequence();
                return false;
            case control::HostCommandType::kFirmwareStatus: {
                const host_ui::RemoteControlModel firmware = remote_control_.Snapshot();
                std::array<char, 96U> status{};
                std::snprintf(
                    status.data(), status.size(), "firmware_status %u %u %u %u %s",
                    static_cast<unsigned>(firmware.firmware_update_state), firmware.firmware_update_available ? 1U : 0U,
                    firmware.firmware_update_installable ? 1U : 0U, firmware.firmware_progress_percent,
                    firmware.latest_firmware_version[0] != '\0' ? firmware.latest_firmware_version.data() : "-");
                SubmitRemoteResult(result, true, status.data());
                return false;
            }
            case control::HostCommandType::kFirmwareUpdate: {
                const bool requested = remote_control_.RequestFirmwareUpdate();
                SubmitRemoteResult(result, requested,
                                   requested ? "firmware_update_requested" : "firmware_update_unavailable");
                return false;
            }
            case control::HostCommandType::kStartApp: {
                const std::optional<uint32_t> app_index = FindApp(command.app_id.data());
                if (!app_index.has_value()) {
                    SubmitRemoteResult(result, false, "app_not_found");
                    return false;
                }
                if (app_controller_.state() == AppLifecycleState::kForeground) {
                    const bool already_running =
                        foreground_index_ == *app_index && command.launch_arguments.count == 0U;
                    SubmitRemoteResult(result, already_running, already_running ? "already_running" : "app_active");
                    return false;
                }
                if (!CanLaunch()) {
                    SubmitRemoteResult(result, false, "lifecycle_busy");
                    return false;
                }
                const char* activation_error = ActivateSelectedApp(*app_index, &command.launch_arguments);
                if (activation_error != nullptr) {
                    SubmitRemoteResult(result, false, activation_error);
                    return false;
                }
                if (app_controller_.state() == AppLifecycleState::kForeground) {
                    SubmitRemoteResult(result, true, "app_started");
                    return true;
                }
                if (app_controller_.state() != AppLifecycleState::kStarting || pending_start_active_) {
                    SubmitRemoteResult(result, false, "app_start_failed");
                    return false;
                }
                pending_start_result_ = result;
                pending_start_deadline_ticks_ = command.deadline_ticks;
                pending_start_active_ = true;
                return true;
            }
            case control::HostCommandType::kStopApp: {
                const AppLifecycleState lifecycle = app_controller_.state();
                if (lifecycle == AppLifecycleState::kNotRunning) {
                    SubmitRemoteResult(result, true, "already_stopped");
                    return false;
                }
                const uint32_t active_index = suspended_index_.value_or(foreground_index_);
                if (command.app_id[0] != '\0' &&
                    std::strcmp(command.app_id.data(), catalog_.apps[active_index].app_id.data()) != 0) {
                    SubmitRemoteResult(result, false, "app_not_active");
                    return false;
                }
                controls_.UpdateAppLifecycle(catalog_.apps[active_index].app_id.data(), "stopping");
                auto stop_result = StopApp(app_controller_);
                if (!stop_result) {
                    controls_.UpdateAppLifecycle(catalog_.apps[active_index].app_id.data(),
                                                 RemoteLifecycleText(app_controller_.state()));
                    SubmitRemoteResult(result, false, "app_stop_failed");
                    return false;
                }
                FinishPendingStart(false, "app_start_cancelled");
                if (suspended_index_.has_value()) {
                    micropixel_check_heap("before Guest snapshot release");
                    shell_.ReleaseGuestSnapshot();
                    micropixel_check_heap("after Guest snapshot release");
                    suspended_snapshot_ = {};
                    suspended_index_.reset();
                } else {
                    LeaveForegroundUi();
                }
                outcome_ = nullptr;
                hall_status_ = catalog_.count == 0U ? host_ui::HallStatus::kNoApps : host_ui::HallStatus::kReady;
                hall_detail_ = 0U;
                controls_.UpdateAppLifecycle(nullptr, "not_running");
                state_ = State::kHall;
                SubmitRemoteResult(result, true, "app_stopped");
                return true;
            }
            case control::HostCommandType::kInstallApp:
                return false;
            case control::HostCommandType::kUninstallApp: {
                if (app_controller_.state() != AppLifecycleState::kNotRunning) {
                    SubmitRemoteResult(result, false, "stop_active_app_before_uninstall");
                    return false;
                }
                if (!FindApp(command.app_id.data()).has_value()) {
                    SubmitRemoteResult(result, true, "already_uninstalled");
                    return false;
                }
                shell_.PauseHallCoverLoading();
                auto uninstall_result = app_store_.UninstallApp(command.app_id.data());
                if (!uninstall_result) {
                    shell_.ResumeHallCoverLoading();
                    SubmitRemoteResult(result, false, AppStoreErrorText(uninstall_result.error()));
                    return false;
                }
                if (!ReloadAppCatalog()) {
                    shell_.ResumeHallCoverLoading();
                    SubmitRemoteResult(result, false, "catalog_refresh_failed");
                    return false;
                }
                SubmitRemoteResult(result, true, "app_uninstalled");
                return true;
            }
        }
        SubmitRemoteResult(result, false, "unsupported_command");
        return false;
    }

    [[nodiscard]] bool HasAppUpdates() const {
        for (uint32_t i = 0; i < catalog_.count; ++i) {
            const auto update = controls_.FindStoreUpdate(catalog_.apps[i].app_id.data());
            if (update.version[0] && update.baseline_sha256 == catalog_.apps[i].sha256) return true;
        }
        return false;
    }

    void UpdateStoreState(bool system_ui = false) {
        control::StoreSnapshot snapshot{};
        const auto revision = controls_.StoreUpdatesRevision();
        if (revision != store_updates_revision_) {
            store_updates_revision_ = revision;
            if (auto* packs = shell_.language_packs()) {
                const auto update = controls_.FindStoreUpdate(packs->active_id());
                packs->SetUpdateVersion(packs->active_id(),
                                        update.version[0] ? update.current_version.data() : packs->active_version(),
                                        update.version.data());
            }
        }
        snapshot.environment = runtime::AppEnvironment(devices_);
        snapshot.idle_ms = shell_.UserIdleMs();
        snapshot.busy = system_ui || app_controller_.state() != AppLifecycleState::kNotRunning ||
                        ReadFirmwareUpdate(remote_control_).in_progress;
        controls_.UpdateStoreSnapshot(snapshot);
    }

    uint32_t staged_install_token_{};

    void ProcessInstallPreflight() {
        control::InstallActivity activity{};
        controls_.CopyInstallActivity(activity);
        if (staged_install_token_ != 0U && (!activity.active || activity.install_token != staged_install_token_ ||
                                            activity.preflight == control::InstallPreflight::kFailed)) {
            app_store_.AbortAppInstall();
            staged_install_token_ = 0U;
            shell_.ResumeHallCoverLoading();
        }
        if (activity.active && activity.preflight == control::InstallPreflight::kPending) {
            const auto capacity = app_store_.CheckAppInstallCapacity(activity.app_id.data(), activity.package_size,
                                                                     activity.package_sha256, false);
            const char* error = !capacity ? AppStoreErrorText(capacity.error()) : nullptr;
            if (!error && !capacity->sufficient()) error = "app_store_full";
            if (!error && app_controller_.state() != AppLifecycleState::kNotRunning)
                error = "stop_active_app_before_install";
            if (!error) {
                shell_.PauseHallCoverLoading();
                auto begun = app_store_.BeginAppInstall(activity.app_id.data(), activity.package_size);
                if (!begun) {
                    error = AppStoreErrorText(begun.error());
                    shell_.ResumeHallCoverLoading();
                } else
                    staged_install_token_ = activity.install_token;
            }
            controls_.CompleteInstallPreflight(activity.source, activity.command_id.data(),
                                               capacity ? capacity->required_bytes : 0U,
                                               capacity ? capacity->free_bytes : 0U, error);
        }
        uint32_t token = 0U;
        size_t offset = 0U;
        std::span<const uint8_t> bytes;
        if (controls_.PollInstallChunk(token, offset, bytes)) {
            controls_.CopyInstallActivity(activity);
            const char* error = "install_cancelled";
            if (activity.active && activity.install_token == token && staged_install_token_ == token &&
                activity.preflight == control::InstallPreflight::kReady) {
                auto written = app_store_.WriteAppInstall(offset, bytes);
                error = written ? nullptr : AppStoreErrorText(written.error());
            }
            controls_.CompleteInstallChunk(token, offset + bytes.size(), error);
        }
    }

    [[nodiscard]] bool ProcessRemoteCommands() {
        UpdateStoreState();
        ProcessInstallPreflight();
        if (RemoteInputSequence().active) {
            ContinueRemoteInputSequence();
            return false;
        }
        auto& command = remote_command_workspace_;
        while (controls_.PollHostCommand(command)) {
            ESP_LOGI(kTag, "Processing Remote Control Host command: type=%u", static_cast<unsigned>(command.type));
            if (ProcessRemoteCommand(command)) {
                return true;
            }
            if (RemoteInputSequence().active) {
                return false;
            }
        }
        return false;
    }

    [[nodiscard]] bool ProcessRemoteCommandsInSystemUi(bool modal = false) {
        UpdateStoreState(true);
        ProcessInstallPreflight();
        if (!modal && shell_.PowerTransitionRequested()) {
            return true;
        }
        if (!modal && ReadFirmwareUpdate(remote_control_).in_progress) {
            return true;
        }
        // Download activity starts before the completed package reaches the
        // command queue. Return to the Hall now so its progress is visible.
        control::InstallActivity install_activity{};
        controls_.CopyInstallActivity(install_activity);
        if (!modal && (install_activity.active || install_activity.error[0] != '\0')) {
            return true;
        }
        if (RemoteInputSequence().active) {
            ContinueRemoteInputSequence();
            return false;
        }
        auto& command = remote_command_workspace_;
        while (controls_.PeekHostCommand(command)) {
            if (command.type != control::HostCommandType::kCaptureScreen &&
                command.type != control::HostCommandType::kInputSequence) {
                return !modal;
            }
            if (!controls_.PollHostCommand(command)) {
                return false;
            }
            ESP_LOGI(kTag, "Processing Remote Control command in System UI: type=%u",
                     static_cast<unsigned>(command.type));
            if (ProcessRemoteCommand(command)) {
                return true;
            }
            if (RemoteInputSequence().active) {
                return false;
            }
        }
        return false;
    }

    void RecordHostFailure(uint32_t detail) {
        outcome_ = nullptr;
        hall_status_ = host_ui::HallStatus::kHostFailure;
        hall_detail_ = detail;
    }

    [[nodiscard]] bool RunHall() {
        if (shell_.PowerTransitionRequested()) {
            return true;
        }
        if (ReadFirmwareUpdate(remote_control_).in_progress) {
            if (!RunFirmwareUpdate(shell_, remote_control_, nullptr)) {
                return false;
            }
        }
        if (shell_.PowerTransitionRequested()) {
            return true;
        }
        if (!ShowCurrentHall()) {
            return false;
        }

        RemoteCommandPump command_pump{
            .poll = [](void* context) { return static_cast<ActiveHost*>(context)->ProcessRemoteCommandsInSystemUi(); },
            .poll_modal =
                [](void* context) { return static_cast<ActiveHost*>(context)->ProcessRemoteCommandsInSystemUi(true); },
            .requires_periodic_poll =
                [](void* context) { return static_cast<ActiveHost*>(context)->RemoteInputSequence().active; },
            .check_store =
                [](void* context) { static_cast<ActiveHost*>(context)->remote_control_.RequestStoreCheck(); },
            .has_app_updates = [](void* context) { return static_cast<ActiveHost*>(context)->HasAppUpdates(); },
            .store_check_state =
                [](void* context) { return static_cast<ActiveHost*>(context)->controls_.StoreCheckState(); },
            .store_update_request_state =
                [](void* context) { return static_cast<ActiveHost*>(context)->controls_.StoreUpdateRequestState(); },
            .fill_store =
                [](void* context, host_ui::AppManagementModel& model) {
                    auto& host = *static_cast<ActiveHost*>(context);
                    for (uint32_t i = 0; i < model.app_count; ++i) {
                        const auto update = host.controls_.FindStoreUpdate(model.apps[i].app_id);
                        model.apps[i].update_version = {};
                        model.apps[i].update_state = {};
                        if (i < host.catalog_.count && update.baseline_sha256 == host.catalog_.apps[i].sha256) {
                            model.apps[i].update_version = update.version;
                            model.apps[i].update_state = update.state;
                        }
                    }
                },
            .update_store_app =
                [](void* context, const char* app_id) {
                    static_cast<ActiveHost*>(context)->remote_control_.RequestStoreAppUpdate(app_id);
                },
            .context = this,
        };

        CpuUsageSampler cpu_sampler;
        cpu_sampler.Reset();
        (void)cpu_sampler.Sample();
        int64_t next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
        int64_t next_hall_status_sample_us = esp_timer_get_time() + kHallStatusSamplePeriodUs;
        for (;;) {
            const TickType_t timeout = DeadlineWaitTimeout(
                status_model_.performance_overlay_enabled ? next_performance_sample_us : next_hall_status_sample_us);
            const auto pending_action = shell_.PollAction(RemoteAwareTimeout(timeout, &command_pump));
            if (shell_.PowerTransitionRequested()) {
                return true;
            }
            if (ProcessRemoteCommands()) {
                return true;
            }
            if (!SyncHallInstallActivity()) {
                return false;
            }
            const int64_t now_us = esp_timer_get_time();
            if (status_model_.performance_overlay_enabled && now_us >= next_performance_sample_us) {
                shell_.UpdatePerformanceOverlay(true, cpu_sampler.Sample());
                next_performance_sample_us = now_us + kPerformanceSamplePeriodUs;
            }
            if (now_us >= next_hall_status_sample_us) {
                RefreshHallStatus(shell_, status_model_, network_, battery_);
                next_hall_status_sample_us = now_us + kHallStatusSamplePeriodUs;
            }
            const auto update = ReadFirmwareUpdate(remote_control_);
            if (update.in_progress || update.available != hall_firmware_update_available_) {
                return true;
            }
            if (!pending_action.has_value()) {
                continue;
            }

            host_ui::SystemUiAction action = *pending_action;
            if (action.type == host_ui::SystemUiActionType::kLaunchApp ||
                action.type == host_ui::SystemUiActionType::kStopApp ||
                action.type == host_ui::SystemUiActionType::kOpenAppActions) {
                if (action.app_index >= hall_model_.app_count) {
                    continue;
                }
                const auto catalog_index = FindApp(hall_model_.apps[action.app_index].app_id);
                if (!catalog_index.has_value()) {
                    continue;
                }
                action.app_index = *catalog_index;
            }
            if (action.type == host_ui::SystemUiActionType::kLaunchApp && action.app_index < catalog_.count) {
                const auto update = controls_.FindStoreUpdate(catalog_.apps[action.app_index].app_id.data());
                if (update.version[0] != '\0' && update.baseline_sha256 == catalog_.apps[action.app_index].sha256)
                    action.type = host_ui::SystemUiActionType::kOpenAppActions;
            }
            if (action.type == host_ui::SystemUiActionType::kRemoteCommandReady) {
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kNetworkStateChanged) {
                RefreshHallStatus(shell_, status_model_, network_, battery_);
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kBatteryStateChanged) {
                RefreshHallStatus(shell_, status_model_, network_, battery_);
                next_hall_status_sample_us = esp_timer_get_time() + kHallStatusSamplePeriodUs;
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kTimeStateChanged) {
                RefreshHallStatus(shell_, status_model_, network_, battery_);
                next_hall_status_sample_us = esp_timer_get_time() + kHallStatusSamplePeriodUs;
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kDismissAppError) {
                if (hall_model_.status == host_ui::HallStatus::kAppFailed) {
                    controls_.DismissInstallFailure();
                    hall_status_ = catalog_.count == 0U ? host_ui::HallStatus::kNoApps : host_ui::HallStatus::kReady;
                    outcome_ = nullptr;
                    if (!ShowCurrentHall()) return false;
                }
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kLaunchApp && action.app_index < catalog_.count &&
                CanLaunch()) {
                ActivateSelectedApp(action.app_index);
                return true;
            }
            if (action.type == host_ui::SystemUiActionType::kStopApp && suspended_index_.has_value() &&
                action.app_index == *suspended_index_) {
                if (!StopSuspendedApp()) {
                    return false;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kOpenStatusLayer) {
                if (!RunStatusLayer(shell_, nullptr, battery_, wifi_, cellular_, status_model_, catalog_,
                                    settings_store_, &command_pump, remote_control_, action.timestamp_us)) {
                    RecordHostFailure(static_cast<uint32_t>(host_ui::SystemUiError::kRenderFailed));
                }
                if (command_pump.unwind_requested) {
                    return true;
                }
                if (!ShowCurrentHall()) {
                    return false;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kOpenWifiSettings) {
                if (!RunWifiSettings(shell_, wifi_, cellular_, status_model_, &command_pump)) {
                    RecordHostFailure(static_cast<uint32_t>(host_ui::SystemUiError::kRenderFailed));
                }
                if (command_pump.unwind_requested) {
                    return true;
                }
                if (!ShowCurrentHall()) {
                    return false;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kOpenSystemMenu ||
                (action.type == host_ui::SystemUiActionType::kOpenAppActions && action.app_index < catalog_.count)) {
                std::optional<uint32_t> launch_request;
                const AppManagementUninstallHandler uninstall_handler{
                    .uninstall =
                        [](void* context, uint32_t app_index) {
                            return static_cast<ActiveHost*>(context)->UninstallInstalledApp(app_index);
                        },
                    .format_external =
                        [](void* context) { return static_cast<ActiveHost*>(context)->FormatExternalStorage(); },
                    .set_locale =
                        [](void* context, const char* locale) {
                            return static_cast<ActiveHost*>(context)->SetLanguage(locale);
                        },
                    .stop_for_language =
                        [](void* context) { return static_cast<ActiveHost*>(context)->StopForLanguage(); },
                    .locale_applied =
                        [](void* context) { (void)static_cast<ActiveHost*>(context)->ReloadAppCatalog(); },
                    .context = this,
                    .available = app_controller_.state() == AppLifecycleState::kNotRunning,
                };
                const bool opened =
                    action.type == host_ui::SystemUiActionType::kOpenAppActions
                        ? RunAppManagement(shell_, catalog_, CanLaunch(), &uninstall_handler, launch_request,
                                           &command_pump, action.app_index)
                        : RunSystemMenu(shell_, battery_, wifi_, cellular_, status_model_, catalog_, settings_store_,
                                        remote_control_, CanLaunch(), &uninstall_handler, launch_request, &command_pump,
                                        effective_locale_.data());
                if (!opened) {
                    RecordHostFailure(static_cast<uint32_t>(host_ui::SystemUiError::kRenderFailed));
                }
                if (command_pump.unwind_requested) {
                    return true;
                }
                if (!ShowCurrentHall()) {
                    return false;
                }
                if (launch_request.has_value() && *launch_request < catalog_.count && CanLaunch()) {
                    ActivateSelectedApp(*launch_request);
                    return true;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                continue;
            }
            if (action.type == host_ui::SystemUiActionType::kOpenFirmwareUpdate) {
                if (!RunFirmwareUpdate(shell_, remote_control_, &command_pump)) {
                    RecordHostFailure(static_cast<uint32_t>(host_ui::SystemUiError::kRenderFailed));
                }
                if (command_pump.unwind_requested) {
                    return true;
                }
                if (!ShowCurrentHall()) {
                    return false;
                }
                cpu_sampler.Reset();
                (void)cpu_sampler.Sample();
                next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
                continue;
            }
            ESP_LOGW(kTag, "ignored invalid App Hall action: type=%u index=%" PRIu32,
                     static_cast<unsigned>(action.type), action.app_index);
        }
    }

    [[nodiscard]] bool StopSuspendedApp() {
        const uint32_t stopped_index = *suspended_index_;
        ESP_LOGI(kTag, "stopping suspended App from Hall: index=%" PRIu32, stopped_index);
        controls_.UpdateAppLifecycle(catalog_.apps[stopped_index].app_id.data(), "stopping");
        auto stopped_result = StopApp(app_controller_);
        if (!stopped_result) {
            ESP_LOGE(kTag, "Hall could not complete suspended App stop: error=%u",
                     static_cast<unsigned>(stopped_result.error()));
            RecordHostFailure(static_cast<uint32_t>(stopped_result.error()));
            controls_.UpdateAppLifecycle(catalog_.apps[stopped_index].app_id.data(),
                                         RemoteLifecycleText(app_controller_.state()));
            return ShowCurrentHall();
        }

        controls_.UpdateAppLifecycle(nullptr, "not_running");
        suspended_index_.reset();
        outcome_ = nullptr;
        hall_status_ = host_ui::HallStatus::kReady;
        hall_detail_ = 0U;
        if (!ShowCurrentHall()) {
            return false;
        }
        micropixel_check_heap("before Guest snapshot release");
        shell_.ReleaseGuestSnapshot();
        micropixel_check_heap("after Guest snapshot release");
        suspended_snapshot_ = {};
        micropixel_log_heap_state("host after Hall App stop");
        return true;
    }

    const char* ActivateSelectedApp(
        uint32_t selected_index,
        const micropixel_system_launch_arguments_response_t* requested_launch_arguments = nullptr) {
        micropixel_system_launch_arguments_response_t launch_arguments{};
        launch_arguments.size = sizeof(launch_arguments);
        if (requested_launch_arguments != nullptr) {
            launch_arguments = *requested_launch_arguments;
        }
        bool resumed_existing = false;
        if (suspended_index_.has_value()) {
            const uint32_t previous_suspended_index = *suspended_index_;
            const bool selected_suspended_app = *suspended_index_ == selected_index && launch_arguments.count == 0U;
            bool guest_view_restored = true;
            if (selected_suspended_app) {
                auto restore_result = shell_.RestoreGuestView();
                if (!restore_result) {
                    ESP_LOGE(kTag, "failed to restore retained Guest view: error=%u",
                             static_cast<unsigned>(restore_result.error()));
                    micropixel_check_heap("before leave Hall");
                    shell_.LeaveHall();
                    micropixel_check_heap("after leave Hall");
                    guest_view_restored = false;
                }
            } else {
                micropixel_check_heap("before Hall launch cover retention");
                shell_.PrepareAppLaunch(selected_index);
                micropixel_check_heap("after Hall launch cover retention");
                micropixel_check_heap("before leave Hall");
                shell_.LeaveHall();
                micropixel_check_heap("after leave Hall");
            }
            micropixel_check_heap("before Guest snapshot release");
            shell_.ReleaseGuestSnapshot();
            micropixel_check_heap("after Guest snapshot release");
            suspended_snapshot_ = {};
            suspended_index_.reset();

            if (selected_suspended_app) {
                if (!guest_view_restored) {
                    (void)StopApp(app_controller_);
                    RecordHostFailure(static_cast<uint32_t>(host_ui::SystemUiError::kRenderFailed));
                    return "guest_view_restore_failed";
                }
                auto resume_result = app_controller_.Resume();
                if (!resume_result) {
                    ESP_LOGE(kTag, "failed to resume suspended App: error=%u",
                             static_cast<unsigned>(resume_result.error()));
                    auto stopped_result = StopApp(app_controller_);
                    RecordHostFailure(static_cast<uint32_t>(resume_result.error()));
                    if (!stopped_result) {
                        hall_detail_ = static_cast<uint32_t>(stopped_result.error());
                    }
                    controls_.UpdateAppLifecycle(nullptr, "not_running");
                    return AppControllerErrorText(resume_result.error());
                }
                controls_.UpdateAppLifecycle(catalog_.apps[selected_index].app_id.data(), "foreground");
                ESP_LOGI(kTag, "resumed selected App: index=%" PRIu32, selected_index);
                resumed_existing = true;
            } else {
                ESP_LOGI(kTag, "switching App: stopping suspended index before launching index=%" PRIu32,
                         selected_index);
                auto stopped_result = StopApp(app_controller_);
                if (!stopped_result) {
                    RecordHostFailure(static_cast<uint32_t>(stopped_result.error()));
                    controls_.UpdateAppLifecycle(catalog_.apps[previous_suspended_index].app_id.data(),
                                                 RemoteLifecycleText(app_controller_.state()));
                    return AppControllerErrorText(stopped_result.error());
                }
                controls_.UpdateAppLifecycle(nullptr, "not_running");
                micropixel_log_heap_state("host after suspended App stop");
            }
        } else {
            micropixel_check_heap("before Hall launch cover retention");
            shell_.PrepareAppLaunch(selected_index);
            micropixel_check_heap("after Hall launch cover retention");
            micropixel_check_heap("before leave Hall");
            shell_.LeaveHall();
            micropixel_check_heap("after leave Hall");
        }

        // Drain any source read before the Guest starts. Each background
        // decode releases its own NOR mapping / NAND copy on completion.
        shell_.PauseHallCoverLoading();

        const runtime::InstalledApp& selected_app = catalog_.apps[selected_index];
        if (!resumed_existing) {
            controls_.UpdateAppLifecycle(selected_app.app_id.data(), "starting");
            ESP_LOGI(kTag, "launching selected App: index=%" PRIu32 " app=%s bytes=%" PRIu32, selected_index,
                     selected_app.app_id.data(), selected_app.bundle_size);
            micropixel_log_heap_state("host before AppController start");
            auto start_result = app_controller_.Start(selected_app, launch_arguments);
            if (!start_result) {
                ESP_LOGE(kTag, "Host could not start the selected AppSession: error=%u",
                         static_cast<unsigned>(start_result.error()));
                RecordHostFailure(static_cast<uint32_t>(start_result.error()));
                controls_.UpdateAppLifecycle(nullptr, "not_running");
                return AppControllerErrorText(start_result.error());
            }
        }

        foreground_index_ = selected_index;
        state_ = State::kForeground;
        return nullptr;
    }

    void RunForeground() {
        CpuUsageSampler cpu_sampler;
        cpu_sampler.Reset();
        (void)cpu_sampler.Sample();
        int64_t next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
        shell_.UpdatePerformanceOverlay(status_model_.performance_overlay_enabled, host_ui::CpuUsageSample{});
        shell_.WatchGuestActions();

        for (;;) {
            if (shell_.PowerTransitionRequested()) {
                return;
            }
            auto completion_result = app_controller_.PollCompletion(pdMS_TO_TICKS(20));
            controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(),
                                         RemoteLifecycleText(app_controller_.state()));
            if (pending_start_active_ && app_controller_.state() == AppLifecycleState::kForeground) {
                FinishPendingStart(true, "app_started");
            }
            if (pending_start_active_ && pending_start_deadline_ticks_ != 0U &&
                static_cast<int32_t>(xTaskGetTickCount() - pending_start_deadline_ticks_) >= 0) {
                FinishPendingStart(false, "command_expired");
                (void)app_controller_.RequestStop();
            }
            if (ProcessRemoteCommands()) {
                return;
            }
            if (ReadFirmwareUpdate(remote_control_).in_progress) {
                if (app_controller_.state() == AppLifecycleState::kForeground) {
                    SuspendToHall(0U);
                }
                return;
            }
            if (!completion_result) {
                ESP_LOGE(kTag, "Host could not join the completed AppSession: error=%u",
                         static_cast<unsigned>(completion_result.error()));
                LeaveForegroundUi();
                RecordHostFailure(static_cast<uint32_t>(completion_result.error()));
                FinishPendingStart(false, AppControllerErrorText(completion_result.error()));
                controls_.UpdateAppLifecycle(nullptr, "not_running");
                state_ = State::kHall;
                return;
            }
            if (completion_result->has_value()) {
                last_outcome_ = **completion_result;
                if (pending_start_active_) {
                    const bool started_and_exited = last_outcome_.completion == runtime::AppCompletion::kExited;
                    FinishPendingStart(started_and_exited,
                                       started_and_exited ? "app_started_and_exited" : "app_start_failed",
                                       &last_outcome_);
                }
                LeaveForegroundUi();
                outcome_ = &last_outcome_;
                hall_status_ = last_outcome_.completion == runtime::AppCompletion::kFailed
                                   ? host_ui::HallStatus::kAppFailed
                                   : host_ui::HallStatus::kAppExited;
                hall_detail_ = last_outcome_.completion == runtime::AppCompletion::kFailed
                                   ? static_cast<uint32_t>(last_outcome_.error)
                                   : 0U;
                if (last_outcome_.completion == runtime::AppCompletion::kFailed) {
                    ESP_LOGE(kTag, "AppSession failed: app=%s phase=%s code=%s detail=%s", last_outcome_.app_id.data(),
                             runtime::AppSessionErrorPhase(last_outcome_.error),
                             runtime::AppSessionErrorCode(last_outcome_.error), last_outcome_.detail.data());
                    ReportAppFailure(last_outcome_);
                }
                micropixel_log_heap_state("host after AppController completion");
                controls_.UpdateAppLifecycle(nullptr, "not_running");
                state_ = State::kHall;
                return;
            }

            const int64_t now_us = esp_timer_get_time();
            if (status_model_.performance_overlay_enabled && now_us >= next_performance_sample_us) {
                shell_.UpdatePerformanceOverlay(true, cpu_sampler.Sample());
                next_performance_sample_us = now_us + kPerformanceSamplePeriodUs;
            }

            const auto action = shell_.PollAction(0U);
            if (shell_.PowerTransitionRequested()) {
                return;
            }
            if (!action.has_value()) {
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kNetworkStateChanged) {
                RefreshNetworkStatus(status_model_, wifi_, cellular_);
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kTimeStateChanged) {
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kOpenStatusLayer) {
                OpenForegroundStatusLayer(action->timestamp_us, cpu_sampler, next_performance_sample_us);
                continue;
            }
            if (action->type == host_ui::SystemUiActionType::kSuspendToHall &&
                app_controller_.state() == AppLifecycleState::kForeground) {
                SuspendToHall(action->timestamp_us);
                return;
            }
            ESP_LOGW(kTag, "ignored Guest system action=%u in lifecycle state=%u", static_cast<unsigned>(action->type),
                     static_cast<unsigned>(app_controller_.state()));
        }
    }

    void OpenForegroundStatusLayer(uint64_t trigger_timestamp_us, CpuUsageSampler& cpu_sampler,
                                   int64_t& next_performance_sample_us) {
        if (app_controller_.state() != AppLifecycleState::kForeground) {
            ESP_LOGW(kTag, "ignored status-layer gesture in lifecycle state=%u",
                     static_cast<unsigned>(app_controller_.state()));
            return;
        }
        controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(), "suspending");
        RemoteCommandPump command_pump{
            .poll = [](void* context) { return static_cast<ActiveHost*>(context)->ProcessRemoteCommandsInSystemUi(); },
            .poll_modal =
                [](void* context) { return static_cast<ActiveHost*>(context)->ProcessRemoteCommandsInSystemUi(true); },
            .requires_periodic_poll =
                [](void* context) { return static_cast<ActiveHost*>(context)->RemoteInputSequence().active; },
            .check_store =
                [](void* context) { static_cast<ActiveHost*>(context)->remote_control_.RequestStoreCheck(); },
            .has_app_updates = [](void* context) { return static_cast<ActiveHost*>(context)->HasAppUpdates(); },
            .store_check_state =
                [](void* context) { return static_cast<ActiveHost*>(context)->controls_.StoreCheckState(); },
            .store_update_request_state =
                [](void* context) { return static_cast<ActiveHost*>(context)->controls_.StoreUpdateRequestState(); },
            .fill_store =
                [](void* context, host_ui::AppManagementModel& model) {
                    auto& host = *static_cast<ActiveHost*>(context);
                    for (uint32_t i = 0; i < model.app_count; ++i) {
                        const auto update = host.controls_.FindStoreUpdate(model.apps[i].app_id);
                        model.apps[i].update_version = {};
                        model.apps[i].update_state = {};
                        if (i < host.catalog_.count && update.baseline_sha256 == host.catalog_.apps[i].sha256) {
                            model.apps[i].update_version = update.version;
                            model.apps[i].update_state = update.state;
                        }
                    }
                },
            .update_store_app =
                [](void* context, const char* app_id) {
                    static_cast<ActiveHost*>(context)->remote_control_.RequestStoreAppUpdate(app_id);
                },
            .context = this,
        };
        if (!RunStatusLayer(shell_, &app_controller_, battery_, wifi_, cellular_, status_model_, catalog_,
                            settings_store_, &command_pump, remote_control_, trigger_timestamp_us)) {
            RecordHostFailure(static_cast<uint32_t>(AppControllerError::kResumeFailed));
        }
        controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(),
                                     RemoteLifecycleText(app_controller_.state()));
        cpu_sampler.Reset();
        (void)cpu_sampler.Sample();
        next_performance_sample_us = esp_timer_get_time() + kPerformanceSamplePeriodUs;
    }

    // A power-off arrives as a request from elsewhere. The restart and the transport
    // mode are chosen in the power menu, with the board awake and nothing pending.
    void RunShutdown(host_power::ShutdownEnd end = host_power::ShutdownEnd::kPowerOff) {
        if (end == host_power::ShutdownEnd::kPowerOff) {
            if (!shell_.PowerOffRequested() || !power_state_.BeginShutdown()) {
                return;
            }
            if (!shell_.ConsumePowerOffRequested()) {
                power_state_.RecoverAwake();
                return;
            }
        } else if (!power_state_.BeginShutdown()) {
            return;
        }

        power_.PrepareForShutdown();
        ESP_LOGI(kTag, "%s sequence started", ShutdownEndText(end));
        if (RemoteInputSequence().active) {
            FinishRemoteInputSequence(false, "device_shutting_down");
        }
        FinishPendingStart(false, "device_shutting_down");
        shell_.StopWatchingGuestActions();
        shell_.UpdatePerformanceOverlay(false, host_ui::CpuUsageSample{});
        shell_.ApplyVolume(0U);

        const AppLifecycleState lifecycle = app_controller_.state();
        if (lifecycle == AppLifecycleState::kNotRunning) {
            const auto completion_result = app_controller_.PollCompletion(pdMS_TO_TICKS(50U));
            if (!completion_result) {
                ESP_LOGW(kTag, "could not collect completed App before power off: error=%u",
                         static_cast<unsigned>(completion_result.error()));
            }
        } else {
            const uint32_t active_index = suspended_index_.value_or(foreground_index_);
            if (active_index < catalog_.count) {
                controls_.UpdateAppLifecycle(catalog_.apps[active_index].app_id.data(), "stopping");
            }
            const auto stop_result = StopApp(app_controller_);
            if (!stop_result) {
                ESP_LOGE(kTag, "could not stop App before power off: error=%u",
                         static_cast<unsigned>(stop_result.error()));
                RecordHostFailure(static_cast<uint32_t>(stop_result.error()));
            } else {
                ESP_LOGI(kTag, "App stopped before power off");
            }
        }
        controls_.UpdateAppLifecycle(nullptr, "not_running");
        suspended_index_.reset();
        suspended_snapshot_ = {};
        micropixel_check_heap("before Guest snapshot release");
        shell_.ReleaseGuestSnapshot();
        micropixel_check_heap("after Guest snapshot release");

        const auto show_result = shell_.ShowShutdown();
        if (!show_result) {
            ESP_LOGE(kTag, "could not show shutdown screen: error=%u", static_cast<unsigned>(show_result.error()));
        }
        remote_control_.Stop(kShutdownRemoteStopTimeout);
        ESP_LOGI(kTag, "shutdown cleanup complete; ending in %s", ShutdownEndText(end));
        switch (end) {
            case host_power::ShutdownEnd::kTransportMode:
                power_.EnterTransportMode();
                [[fallthrough]];
            case host_power::ShutdownEnd::kRestart:
                esp_restart();
                [[fallthrough]];
            case host_power::ShutdownEnd::kPowerOff:
                break;
        }
        power_.PowerOff();
        // Not reached.
        std::abort();
    }

    // A long press of the power key reached the top of Run(). In the foreground the App
    // is suspended for the time the menu is up; behind the Hall a suspended App stays as
    // it is.
    void RunPowerMenu() {
        // Only what a modal loop needs: the menu keeps serving Remote Control, and an
        // active input sequence must not wait for a key press the menu keeps from arriving.
        RemoteCommandPump command_pump{
            .poll = [](void* context) { return static_cast<ActiveHost*>(context)->ProcessRemoteCommandsInSystemUi(); },
            .poll_modal =
                [](void* context) { return static_cast<ActiveHost*>(context)->ProcessRemoteCommandsInSystemUi(true); },
            .requires_periodic_poll =
                [](void* context) { return static_cast<ActiveHost*>(context)->RemoteInputSequence().active; },
            .context = this,
        };
        std::unique_lock<std::mutex> shutdown_reservation;
        const auto choice = RunPowerMenuLoop(shell_, state_ == State::kForeground ? &app_controller_ : nullptr,
                                             remote_control_, shutdown_reservation, &command_pump);
        if (!choice.has_value()) {
            return;
        }
        if (*choice == host_ui::PowerMenuChoice::kPowerOff) {
            // The same entry as a shutdown asked for from elsewhere. An App the menu left
            // suspended is stopped by the sequence, like one suspended for the status
            // layer; going around the request is what left it suspended with the board on.
            (void)shell_.NotifyPowerOffRequested(static_cast<uint64_t>(esp_timer_get_time()));
        }
        RunShutdown(ShutdownEndFor(*choice));
    }

    void RunPowerCycle() {
        if (ReadFirmwareUpdate(remote_control_).in_progress) {
            (void)shell_.ConsumePowerButtonPressed();
            shell_.NotifyPowerCycleCompleted();
            ESP_LOGW(kTag, "power button ignored while firmware update is in progress");
            return;
        }
        if (!shell_.PowerButtonPressed() || !power_state_.BeginSleep()) {
            return;
        }
        if (!shell_.ConsumePowerButtonPressed()) {
            power_state_.RecoverAwake();
            return;
        }

        if (RemoteInputSequence().active) {
            FinishRemoteInputSequence(false, "power_transition");
        }

        bool resume_foreground = false;
        bool moved_to_hall = false;
        if (state_ == State::kForeground) {
            const AppLifecycleState lifecycle = app_controller_.state();
            if (lifecycle == AppLifecycleState::kForeground) {
                controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(), "suspending");
                const auto suspend_result = app_controller_.Suspend(kPowerSuspendTimeout);
                if (suspend_result) {
                    resume_foreground = true;
                    shell_.StopWatchingGuestActions();
                    controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(), "suspended");
                } else {
                    ESP_LOGE(kTag, "App did not reach the power suspend safe point: error=%u",
                             static_cast<unsigned>(suspend_result.error()));
                    RecordHostFailure(static_cast<uint32_t>(suspend_result.error()));
                }
            } else if (lifecycle == AppLifecycleState::kSuspended) {
                resume_foreground = true;
            }

            if (!resume_foreground) {
                FinishPendingStart(false, "power_transition");
                if (lifecycle == AppLifecycleState::kNotRunning) {
                    const auto completion_result = app_controller_.PollCompletion(pdMS_TO_TICKS(50U));
                    if (!completion_result) {
                        RecordHostFailure(static_cast<uint32_t>(completion_result.error()));
                    }
                    controls_.UpdateAppLifecycle(nullptr, "not_running");
                } else {
                    const auto stopped_result = StopApp(app_controller_);
                    if (!stopped_result) {
                        ESP_LOGE(kTag, "could not stop App before low power: error=%u",
                                 static_cast<unsigned>(stopped_result.error()));
                        RecordHostFailure(static_cast<uint32_t>(stopped_result.error()));
                        controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(),
                                                     RemoteLifecycleText(app_controller_.state()));
                    } else {
                        controls_.UpdateAppLifecycle(nullptr, "not_running");
                    }
                }
                suspended_index_.reset();
                suspended_snapshot_ = {};
                micropixel_check_heap("before Guest snapshot release");
                shell_.ReleaseGuestSnapshot();
                micropixel_check_heap("after Guest snapshot release");
                LeaveForegroundUi();
                state_ = State::kHall;
                moved_to_hall = true;
            }
        }

        host_power::FadeBrightness(shell_, status_model_.brightness_percent, 0U);
        if (!power_state_.MarkAsleep()) {
            power_state_.RecoverAwake();
            if (resume_foreground) {
                (void)app_controller_.Resume();
            }
            host_power::FadeBrightness(shell_, 0U, status_model_.brightness_percent);
            shell_.NotifyPowerCycleCompleted();
            return;
        }

        const auto sleep_result = remote_control_.EnterLowPower(power_);
        if (!power_state_.BeginWake()) {
            power_state_.RecoverAwake();
        }
        if (!sleep_result) {
            ESP_LOGE(kTag, "low-power cycle failed: %s", host_power::ErrorText(sleep_result.error()));
        }

        if (resume_foreground) {
            const auto resume_result = app_controller_.Resume();
            if (!resume_result) {
                ESP_LOGE(kTag, "failed to resume App after wake: error=%u",
                         static_cast<unsigned>(resume_result.error()));
                (void)StopApp(app_controller_);
                RecordHostFailure(static_cast<uint32_t>(resume_result.error()));
                controls_.UpdateAppLifecycle(nullptr, "not_running");
                LeaveForegroundUi();
                state_ = State::kHall;
                moved_to_hall = true;
            } else {
                controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(), "foreground");
            }
        }

        const bool display_restored =
            sleep_result.has_value() || sleep_result.error() != device::PowerError::kDisplayRestore;
        if (moved_to_hall && display_restored && !ShowCurrentHall()) {
            RecordHostFailure(static_cast<uint32_t>(host_ui::SystemUiError::kRenderFailed));
        }
        host_power::FadeBrightness(shell_, 0U, status_model_.brightness_percent);
        if (!power_state_.FinishWake()) {
            power_state_.RecoverAwake();
        }
        shell_.NotifyPowerCycleCompleted();
    }

    void SuspendToHall(uint64_t trigger_timestamp_us) {
        const int64_t suspend_started_us = esp_timer_get_time();
        if (trigger_timestamp_us == 0U) {
            trigger_timestamp_us = static_cast<uint64_t>(suspend_started_us);
        }
        micropixel_check_heap("before suspend to Hall");
        auto suspend_result = app_controller_.Suspend(pdMS_TO_TICKS(500));
        micropixel_check_heap("after suspend to Hall");
        if (!suspend_result) {
            ESP_LOGE(kTag, "failed to suspend App for Hall: error=%u", static_cast<unsigned>(suspend_result.error()));
            RecordHostFailure(static_cast<uint32_t>(suspend_result.error()));
            controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(),
                                         RemoteLifecycleText(app_controller_.state()));
            return;
        }
        controls_.UpdateAppLifecycle(catalog_.apps[foreground_index_].app_id.data(), "suspended");
        const int64_t suspend_completed_us = esp_timer_get_time();
        // The platform transition source is the final displayed framebuffer.
        // Remove the Host performance HUD before capture so it cannot be
        // scaled into the suspended App card as part of the Guest image.
        LeaveForegroundUi();
        micropixel_check_heap("before Hall capture and transition");
        auto snapshot_result = shell_.CaptureGuestFrame(foreground_index_, trigger_timestamp_us);
        micropixel_check_heap("after Hall capture and transition");
        const int64_t snapshot_completed_us = esp_timer_get_time();
        if (snapshot_result) {
            suspended_snapshot_ = *snapshot_result;
        } else {
            suspended_snapshot_ = {};
            ESP_LOGW(kTag, "running-card snapshot unavailable: error=%u; using Flash cover",
                     static_cast<unsigned>(snapshot_result.error()));
        }
        suspended_index_ = foreground_index_;
        outcome_ = nullptr;
        hall_status_ = host_ui::HallStatus::kReady;
        hall_detail_ = 0U;
        hall_transition_trigger_us_ = trigger_timestamp_us;
        ESP_LOGI(kTag,
                 "Hall preparation timing: trigger-to-host=%" PRIu64 " us suspend=%" PRIu64 " us snapshot=%" PRIu64
                 " us trigger-to-snapshot=%" PRIu64 " us",
                 static_cast<uint64_t>(suspend_started_us) - trigger_timestamp_us,
                 static_cast<uint64_t>(suspend_completed_us - suspend_started_us),
                 static_cast<uint64_t>(snapshot_completed_us - suspend_completed_us),
                 static_cast<uint64_t>(snapshot_completed_us) - trigger_timestamp_us);
        ESP_LOGI(kTag, "suspended App moved to Hall: index=%" PRIu32, foreground_index_);
        state_ = State::kHall;
    }

    void LeaveForegroundUi() {
        shell_.StopWatchingGuestActions();
        shell_.UpdatePerformanceOverlay(false, host_ui::CpuUsageSample{});
    }

    host_ui::HallModel hall_model_{};
    runtime::InstalledAppCatalog catalog_;
    runtime::AppStore& app_store_;
    AppController app_controller_;
    device::DeviceServices& devices_;
    host_ui::SystemShell& shell_;
    device::Battery& battery_;
    host::network::Network& network_;
    device::Wifi& wifi_;
    device::Cellular& cellular_;
    device::Power& power_;
    HostPowerStateMachine& power_state_;
    host_ui::StatusLayerModel& status_model_;
    host_ui::SystemSettingsStore& settings_store_;
    control::ControlDispatcher& controls_;
    remote_control::RemoteControlAgent& remote_control_;
    runtime::AppRuntime& app_runtime_;
    std::array<char, MICROPIXEL_BUNDLE_LOCALE_MAX_LENGTH + 1U> effective_locale_{};
    State state_{State::kHall};
    runtime::AppRunOutcome last_outcome_{};
    const runtime::AppRunOutcome* outcome_{};
    host_ui::HallStatus hall_status_;
    uint32_t hall_detail_{};
    uint32_t foreground_index_{};
    std::optional<uint32_t> suspended_index_;
    host_ui::HallCoverModel suspended_snapshot_{};
    control::InstallActivity hall_install_activity_{};
    uint64_t hall_transition_trigger_us_{};
    bool ready_logged_{};
    bool hall_firmware_update_available_{};
    uint32_t store_updates_revision_{};
    // ActiveHost itself is allocated in PSRAM. Keep the large Remote Control
    // protocol workspaces here instead of creating process-lifetime SRAM
    // statics for each command-processing path.
    RemoteInputSequenceState remote_input_sequence_{};
    control::HostCommand remote_command_workspace_{};
    control::HostResult remote_result_workspace_{};
    control::HostResult pending_start_result_{};
    TickType_t pending_start_deadline_ticks_{};
    bool pending_start_active_{};
};

}  // namespace

HostController::HostController(device::DeviceServices& devices, runtime::AppStore& app_store, device::Battery& battery,
                               host::network::Network& network, device::Power& power, host_ui::SystemShell& shell,
                               control::ControlDispatcher& controls, logging::SystemLogBuffer& system_logs,
                               remote_control::RemoteControlAgent& remote_control,
                               work::BackgroundExecutor& background_executor)
    : devices_(devices),
      app_store_(app_store),
      battery_(battery),
      network_(network),
      wifi_(network.WifiControl()),
      cellular_(network.CellularControl()),
      power_(power),
      shell_(shell),
      controls_(controls),
      system_logs_(system_logs),
      remote_control_(remote_control),
      background_executor_(background_executor) {
    battery_.SetStateChangeSink(
        [](void* context) { static_cast<host_ui::SystemShell*>(context)->NotifyBatteryStateChanged(); }, &shell_);
    network_.SetStateChangeSink(
        [](void* context) {
            auto* controller = static_cast<HostController*>(context);
            controller->shell_.NotifyNetworkStateChanged();
            controller->remote_control_.NotifyNetworkChanged();
        },
        this);
    controls_.SetCommandReadySink(
        [](void* context) { static_cast<host_ui::SystemShell*>(context)->NotifyRemoteCommandReady(); }, &shell_);
    devices_.input().SetActivitySink(
        [](void* context) { static_cast<host_ui::SystemShell*>(context)->NotifyUserActivity(); }, &shell_);
    power_.SetPowerButtonSink(
        [](void* context, uint64_t timestamp_us) {
            auto* controller = static_cast<HostController*>(context);
            // A click during the wake fade is the next request where the board's key asks
            // for that: the screen is on by then, and the cycle it asks for only begins
            // once the fade is over. Other keys leave it ignored until the board is awake.
            const HostPowerState state = controller->power_state_.state();
            if (state != HostPowerState::kAwake &&
                (state != HostPowerState::kWaking || !controller->power_.AcceptsPowerClickWhileWaking())) {
                return false;
            }
            return controller->shell_.NotifyPowerButtonPressed(timestamp_us);
        },
        this);
    power_.SetPowerOffButtonSink(
        [](void* context, uint64_t timestamp_us) {
            auto* controller = static_cast<HostController*>(context);
            if (controller->power_state_.state() != HostPowerState::kAwake ||
                controller->shell_.PowerTransitionRequested()) {
                return false;
            }
            return controller->shell_.NotifyPowerOffRequested(timestamp_us);
        },
        this);
#if CONFIG_MICROPIXEL_POWER_KEY_MENU
    power_.SetPowerLongPressSink(
        [](void* context, uint64_t timestamp_us) {
            auto* controller = static_cast<HostController*>(context);
            if (controller->power_state_.state() != HostPowerState::kAwake ||
                controller->shell_.PowerTransitionRequested()) {
                return false;
            }
            return controller->shell_.NotifyPowerLongPress(timestamp_us);
        },
        this);
#endif
}

HostController::~HostController() {
    devices_.input().SetActivitySink(nullptr, nullptr);
    controls_.SetCommandReadySink(nullptr, nullptr);
    remote_control_.Stop();
    battery_.SetStateChangeSink(nullptr, nullptr);
    network_.SetStateChangeSink(nullptr, nullptr);
    power_.SetPowerButtonSink(nullptr, nullptr);
    power_.SetPowerOffButtonSink(nullptr, nullptr);
#if CONFIG_MICROPIXEL_POWER_KEY_MENU
    power_.SetPowerLongPressSink(nullptr, nullptr);
#endif
}

void HostController::Run() {
    vTaskPrioritySet(nullptr, task_policy::kHostPriority);
    ESP_LOGI(kTag, "Host supervisor task priority=%u", static_cast<unsigned>(uxTaskPriorityGet(nullptr)));

    host_ui::SystemSettingsStore settings_store;
    if (!settings_store.Initialize()) {
        ESP_LOGW(kTag, "Host settings persistence is unavailable; using defaults for this boot");
    }
    host_ui::StatusLayerModel status_model{};
    if (settings_store.ready() && !settings_store.Load(status_model)) {
        ESP_LOGW(kTag, "Host settings could not be restored; using safe defaults");
    }
    status_model.idle_power_action = power_.GetIdlePowerAction();
    if (status_model.idle_power_action == device::IdlePowerAction::kDisabled) {
        status_model.auto_sleep_timeout_minutes = 0U;
    }
    host_ui::SystemLocaleState locale;
    if (settings_store.ready() && !settings_store.LoadLocale(locale)) {
        ESP_LOGW(kTag, "requested Locale could not be restored; using %s", host_ui::kDefaultLocale.data());
    }
    locale.ResolveEffective(kBuiltinLocales);
    if (locale.effective() != "en" &&
        (!shell_.language_packs() || !shell_.language_packs()->Restore(locale.effective()))) {
        constexpr std::array<std::string_view, 1> fallback{"en"};
        locale.ResolveEffective(fallback);
    }
    if (locale.requested() != locale.effective()) {
        ESP_LOGW(kTag, "requested Locale %s is unavailable; effective Locale is %s", locale.requested_c_str(),
                 locale.effective_c_str());
    } else {
        ESP_LOGI(kTag, "effective Locale: %s", locale.effective_c_str());
    }
    host_ui::SetDisplayLocale(locale.effective());
    shell_.ConfigureAutoSleep(
        status_model.auto_sleep_timeout_minutes,
        [](void* context, bool& connected) {
            auto* controller = static_cast<HostController*>(context);
            const device::BatterySnapshot snapshot = controller->battery_.Snapshot();
            connected = snapshot.external_power_connected;
            return snapshot.external_power_available;
        },
        this, status_model.idle_power_action);
    InitializeHostSettings(settings_store, status_model, wifi_, cellular_, remote_control_);
    shell_.ApplyTheme(status_model.theme_mode);
    shell_.ApplyBrightness(status_model.brightness_percent);
    shell_.ApplyVolume(status_model.volume_percent);

    auto catalog = MakePsramObject<runtime::InstalledAppCatalog>();
    if (catalog == nullptr) {
        ESP_LOGE(kTag, "failed to allocate App Store catalog");
        return;
    }
    auto catalog_result = runtime::ScanInstalledApps(app_store_, *catalog, locale.effective());
    if (!catalog_result) {
        ESP_LOGE(kTag, "App Store catalog scan failed");
        catalog->Reset();
        UpdateControlCatalog(controls_, *catalog);
        controls_.UpdateAppLifecycle(nullptr, "not_running");
        RunUnavailableHall(shell_, network_, battery_, wifi_, cellular_, power_, power_state_, *catalog,
                           host_ui::HallStatus::kNoApps, static_cast<uint32_t>(catalog_result.error()), status_model,
                           settings_store, remote_control_);
        return;
    }
    UpdateControlCatalog(controls_, *catalog);
    controls_.UpdateAppLifecycle(nullptr, "not_running");

    auto runtime_result =
        runtime::AppRuntime::Initialize(devices_, background_executor_, locale.effective(), &system_logs_);
    if (!runtime_result) {
        ESP_LOGE(kTag, "AppRuntime initialization failed: error=%u", static_cast<unsigned>(runtime_result.error()));
        RunUnavailableHall(shell_, network_, battery_, wifi_, cellular_, power_, power_state_, *catalog,
                           host_ui::HallStatus::kRuntimeUnavailable, static_cast<uint32_t>(runtime_result.error()),
                           status_model, settings_store, remote_control_);
        return;
    }

    runtime::AppRuntime app_runtime = std::move(*runtime_result);
    auto active_host = MakePsramObject<ActiveHost>(std::move(*catalog), app_store_, app_runtime, devices_, shell_,
                                                   battery_, network_, power_, power_state_, status_model,
                                                   settings_store, controls_, remote_control_, locale.effective());
    if (active_host == nullptr) {
        ESP_LOGE(kTag, "failed to allocate ActiveHost state");
        RunUnavailableHall(shell_, network_, battery_, wifi_, cellular_, power_, power_state_, *catalog,
                           host_ui::HallStatus::kRuntimeUnavailable,
                           static_cast<uint32_t>(AppControllerError::kUnavailable), status_model, settings_store,
                           remote_control_);
        return;
    }
    if (!active_host->Valid()) {
        ESP_LOGE(kTag, "AppController initialization failed");
        RunUnavailableHall(shell_, network_, battery_, wifi_, cellular_, power_, power_state_, active_host->catalog(),
                           host_ui::HallStatus::kRuntimeUnavailable,
                           static_cast<uint32_t>(AppControllerError::kUnavailable), status_model, settings_store,
                           remote_control_);
        return;
    }
    active_host->Run();
}

}  // namespace micropixel::firmware
