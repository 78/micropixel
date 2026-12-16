#include "runtime/app_runtime.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "device/device_services.hpp"
#include "esp_log.h"
#include "runtime/abi/abi_bridge.h"
#include "runtime/bundle/app_environment.hpp"
#include "runtime/guest_log_sink.hpp"
#include "runtime/wamr/diagnostics.h"
#include "sdkconfig.h"
#include "work/background_executor.hpp"

namespace micropixel::runtime {
namespace {

constexpr char kTag[] = "micropixel_runtime";

void CopyAppId(const char* source, std::array<char, MICROPIXEL_BUNDLE_APP_ID_MAX_LENGTH + 1U>& destination) {
    (void)std::snprintf(destination.data(), destination.size(), "%s", source);
}

}  // namespace

AppRuntime::AppRuntime(device::DeviceServices& devices, work::BackgroundExecutor& background_executor, WamrRuntime wamr,
                       SemaphoreHandle_t session_mutex, std::string_view effective_locale, GuestLogSink* log_sink,
                       AppStore* app_store)
    : devices_(devices),
      background_executor_(background_executor),
      log_sink_(log_sink),
      app_store_(app_store),
      wamr_(std::move(wamr)),
      session_mutex_(session_mutex) {
    if (effective_locale.empty() || effective_locale.size() > MICROPIXEL_LOCALE_TAG_MAX_BYTES) {
        effective_locale = "en";
    }
    std::copy(effective_locale.begin(), effective_locale.end(), effective_locale_.begin());
}

AppRuntime::AppRuntime(AppRuntime&& other) noexcept
    : devices_(other.devices_),
      background_executor_(other.background_executor_),
      log_sink_(other.log_sink_),
      app_store_(other.app_store_),
      wamr_(std::move(other.wamr_)),
      session_mutex_(std::exchange(other.session_mutex_, nullptr)),
      active_session_(std::exchange(other.active_session_, nullptr)),
      effective_locale_(other.effective_locale_),
      session_active_(std::exchange(other.session_active_, false)),
      stop_requested_(std::exchange(other.stop_requested_, false)) {}

AppRuntime::~AppRuntime() {
    if (session_mutex_ != nullptr) {
        vSemaphoreDelete(session_mutex_);
        session_mutex_ = nullptr;
    }
}

bool AppRuntime::TakeSessionLock() {
    return session_mutex_ != nullptr && xSemaphoreTake(session_mutex_, portMAX_DELAY) == pdTRUE;
}

void AppRuntime::GiveSessionLock() {
    if (session_mutex_ != nullptr) {
        (void)xSemaphoreGive(session_mutex_);
    }
}

std::expected<AppRuntime, AppRuntimeError> AppRuntime::Initialize(device::DeviceServices& devices,
                                                                  work::BackgroundExecutor& background_executor,
                                                                  std::string_view effective_locale,
                                                                  GuestLogSink* log_sink, AppStore* app_store) {
    auto runtime_result = WamrRuntime::Initialize();
    if (!runtime_result) {
        ESP_LOGE(kTag, "%s", runtime_result.error().message.data());
        return std::unexpected(AppRuntimeError::kRuntimeInitialization);
    }
    WamrRuntime wamr = std::move(*runtime_result);
    micropixel_log_heap_state("WAMR initialized");
    ESP_LOGI(kTag,
             "Guest elastic memory: linear-ceiling=%d pages, PSRAM-reserve=%d bytes, max child threads=%d, "
             "watchdog=%d ms",
             CONFIG_MICROPIXEL_GUEST_LINEAR_MEMORY_MAX_PAGES, CONFIG_MICROPIXEL_GUEST_PSRAM_RESERVE_BYTES,
             CONFIG_WAMR_RUNTIME_MAX_GUEST_THREADS, CONFIG_WAMR_DEFAULT_WATCHDOG_TIMEOUT_MS);

    if (!micropixel_register_native_apis()) {
        ESP_LOGE(kTag, "failed to register Host native APIs");
        return std::unexpected(AppRuntimeError::kNativeApiRegistration);
    }
    SemaphoreHandle_t session_mutex = xSemaphoreCreateMutex();
    if (session_mutex == nullptr) {
        ESP_LOGE(kTag, "failed to create AppSession synchronization mutex");
        return std::unexpected(AppRuntimeError::kSynchronization);
    }
    ESP_LOGI(kTag, "process-wide WAMR runtime ready");
    return AppRuntime(devices, background_executor, std::move(wamr), session_mutex, effective_locale, log_sink,
                      app_store);
}

bool AppRuntime::SetEffectiveLocale(std::string_view effective_locale) {
    if (effective_locale.empty() || effective_locale.size() > MICROPIXEL_LOCALE_TAG_MAX_BYTES || !TakeSessionLock()) {
        return false;
    }
    if (session_active_) {
        GiveSessionLock();
        return false;
    }
    effective_locale_.fill('\0');
    std::copy(effective_locale.begin(), effective_locale.end(), effective_locale_.begin());
    GiveSessionLock();
    return true;
}

AppRunOutcome AppRuntime::RunApp(const InstalledApp& app,
                                 const micropixel_system_launch_arguments_response_t& launch_arguments,
                                 AppSessionReadySink ready_sink, void* ready_context) {
    AppRunOutcome outcome;
    CopyAppId(app.app_id.data(), outcome.app_id);
    micropixel_bundle_metadata_t metadata{};
    const auto environment = AppEnvironment(devices_);
    if (!micropixel_read_bundle_metadata(&app.source, &metadata) ||
        !micropixel_app_runtime_compatible(&metadata.requirements, &environment)) {
        outcome.error = AppSessionError::kPackageLoad;
        (void)std::snprintf(outcome.detail.data(), outcome.detail.size(), "application requirements are not satisfied");
        return outcome;
    }
    if (!TakeSessionLock()) {
        outcome.error = AppSessionError::kRuntimeSynchronization;
        (void)std::snprintf(outcome.detail.data(), outcome.detail.size(), "%s", "unable to lock AppSession state");
        ESP_LOGE(kTag, "unable to lock AppSession state");
        return outcome;
    }
    if (session_active_) {
        GiveSessionLock();
        outcome.error = AppSessionError::kSessionAlreadyActive;
        (void)std::snprintf(outcome.detail.data(), outcome.detail.size(), "%s",
                            "another AppSession already owns the runtime");
        ESP_LOGE(kTag, "rejected a second concurrent AppSession");
        return outcome;
    }
    if (!micropixel_app_font_compatible(&metadata.requirements, effective_locale_.data())) {
        GiveSessionLock();
        outcome.error = AppSessionError::kRequiredFont;
        (void)std::snprintf(outcome.detail.data(), outcome.detail.size(), "%s", metadata.requirements.system_font);
        return outcome;
    }
    session_active_ = true;
    stop_requested_ = false;
    GiveSessionLock();

    micropixel_log_heap_state("AppSession create begin");
    auto session_result = AppSession::Create(devices_, background_executor_, app.source, effective_locale_.data(),
                                             launch_arguments, log_sink_, app_store_);
    if (!session_result) {
        if (session_result.error().app_id[0] != '\0') {
            outcome.app_id = session_result.error().app_id;
        }
        outcome.error = session_result.error().code;
        outcome.detail = session_result.error().detail;
        outcome.exit_code = session_result.error().exit_code;
        outcome.has_exit_code = session_result.error().has_exit_code;
        if (TakeSessionLock()) {
            if (stop_requested_) {
                outcome.completion = AppCompletion::kStopped;
            }
            session_active_ = false;
            stop_requested_ = false;
            GiveSessionLock();
        }
        micropixel_log_heap_state("AppSession create failed");
        return outcome;
    }

    {
        AppSession session = std::move(*session_result);
        CopyAppId(session.app_id(), outcome.app_id);
        bool stop_before_run = false;
        if (TakeSessionLock()) {
            active_session_ = &session;
            stop_before_run = stop_requested_;
            GiveSessionLock();
        }
        if (ready_sink != nullptr) {
            ready_sink(ready_context);
        }
        if (stop_before_run) {
            session.RequestStop();
        }
        auto run_result = session.Run();
        bool stopped = false;
        if (TakeSessionLock()) {
            stopped = stop_requested_;
            active_session_ = nullptr;
            GiveSessionLock();
        }
        if (stopped) {
            outcome.completion = AppCompletion::kStopped;
        } else if (run_result) {
            outcome.completion = AppCompletion::kExited;
        } else {
            outcome.error = run_result.error().code;
            outcome.detail = run_result.error().detail;
            outcome.exit_code = run_result.error().exit_code;
            outcome.has_exit_code = run_result.error().has_exit_code;
        }
    }

    if (TakeSessionLock()) {
        session_active_ = false;
        stop_requested_ = false;
        GiveSessionLock();
    }

    micropixel_log_heap_state("AppSession cleanup complete");
    micropixel_log_stack_profiles();
    const char* completion = outcome.completion == AppCompletion::kExited
                                 ? "exited"
                                 : (outcome.completion == AppCompletion::kStopped ? "stopped" : "failed");
    ESP_LOGI(kTag, "AppSession finished: app=%s result=%s", outcome.app_id.data(), completion);
    return outcome;
}

bool AppRuntime::RequestStop() {
    if (!TakeSessionLock()) {
        return false;
    }
    if (!session_active_) {
        GiveSessionLock();
        return false;
    }
    stop_requested_ = true;
    if (active_session_ != nullptr) {
        active_session_->RequestStop();
    }
    GiveSessionLock();
    return true;
}

bool AppRuntime::ForceStop() {
    if (!TakeSessionLock()) {
        return false;
    }
    if (!session_active_ || active_session_ == nullptr) {
        GiveSessionLock();
        return false;
    }
    stop_requested_ = true;
    active_session_->ForceStop();
    GiveSessionLock();
    return true;
}

bool AppRuntime::RequestSuspend(TickType_t timeout) {
    if (!TakeSessionLock()) {
        return false;
    }
    const bool suspended = active_session_ != nullptr && active_session_->Suspend(timeout);
    GiveSessionLock();
    return suspended;
}

bool AppRuntime::RequestResume() {
    if (!TakeSessionLock()) {
        return false;
    }
    const bool resumed = active_session_ != nullptr && active_session_->Resume();
    GiveSessionLock();
    return resumed;
}

}  // namespace micropixel::runtime
