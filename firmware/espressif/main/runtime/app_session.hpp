#ifndef MICROPIXEL_RUNTIME_APP_SESSION_HPP
#define MICROPIXEL_RUNTIME_APP_SESSION_HPP

#include <array>
#include <atomic>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>

#include "abi/micropixel_abi.h"
#include "freertos/FreeRTOS.h"
#include "runtime/bundle/aot_package.hpp"
#include "runtime/wamr/wamr_runtime.hpp"

namespace micropixel::device {
class DeviceServices;
}

namespace micropixel::work {
class BackgroundExecutor;
}

namespace micropixel::runtime {

class GuestContext;
class GuestLogSink;

enum class AppSessionError {
    kPackageLoad,
    kLaunchBitmap,
    kModuleLoad,
    kGuestInstantiation,
    kExecEnvironment,
    kMissingEntry,
    kGuestServices,
    kConformanceTestHook,
    kWatchdogTimeout,
    kGuestTrap,
    kGuestExit,
    kSessionAlreadyActive,
    kRuntimeSynchronization,
    kRequiredFont,
};

class AppStore;

struct AppSessionFailure final {
    AppSessionError code{};
    std::array<char, MICROPIXEL_BUNDLE_APP_ID_MAX_LENGTH + 1U> app_id{};
    std::array<char, 256U> detail{};
    int32_t exit_code{};
    bool has_exit_code{};
};

[[nodiscard]] const char* AppSessionErrorCode(AppSessionError error);
[[nodiscard]] const char* AppSessionErrorPhase(AppSessionError error);

// Owns every resource belonging to one runnable Guest. Destruction tears the
// instance down in reverse order and leaves process-wide WAMR state intact.
class AppSession final {
   public:
    AppSession(const AppSession&) = delete;
    AppSession& operator=(const AppSession&) = delete;
    AppSession(AppSession&& other) noexcept;
    AppSession& operator=(AppSession&& other) = delete;
    ~AppSession();

    [[nodiscard]] static std::expected<AppSession, AppSessionFailure> Create(
        device::DeviceServices& devices, work::BackgroundExecutor& background_executor,
        const micropixel_bundle_source_t& source, std::string_view effective_locale,
        const micropixel_system_launch_arguments_response_t& launch_arguments, GuestLogSink* log_sink = nullptr,
        AppStore* app_store = nullptr);
    [[nodiscard]] std::expected<void, AppSessionFailure> Run();
    [[nodiscard]] bool Suspend(TickType_t timeout);
    [[nodiscard]] bool Resume();
    void RequestStop();
    void ForceStop();
    [[nodiscard]] const char* app_id() const;  // NOLINT(readability-identifier-naming)

   private:
    struct ContextDeleter {
        void operator()(GuestContext* context) const;
    };
    using ContextPtr = std::unique_ptr<GuestContext, ContextDeleter>;

    AppSession(device::DeviceServices& devices, AotPackage package, LoadedModule module, GuestInstance guest,
               wasm_function_inst_t entry, ContextPtr context, std::unique_ptr<GuestContextBinding> context_binding);

    device::DeviceServices& devices_;
    AotPackage package_;
    LoadedModule module_;
    GuestInstance guest_;
    wasm_function_inst_t entry_{};
    ContextPtr context_;
    std::unique_ptr<GuestContextBinding> context_binding_;
    std::atomic<bool> stop_requested_{};
};

}  // namespace micropixel::runtime

#endif
