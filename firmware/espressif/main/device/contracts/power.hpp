#ifndef MICROPIXEL_DEVICE_POWER_HPP
#define MICROPIXEL_DEVICE_POWER_HPP

#include <cstdint>
#include <cstdlib>
#include <expected>

namespace micropixel::device {

enum class IdlePowerAction : uint8_t {
    kSleep,
    kPowerOff,
    kDisabled,
};

enum class PowerError {
    kUnavailable,
    kWakeSource,
    kDisplayPrepare,
    kDisplayShutdown,
    kSleepRejected,
    kDisplayRestore,
};

// Returns true only when Host accepted this click as the start of a new power
// request. The board driver uses the result to preserve the original press
// generation while a power transition is already in progress.
using PowerButtonSink = bool (*)(void* context, uint64_t timestamp_us);
using PowerOffButtonSink = bool (*)(void* context, uint64_t timestamp_us);

// Host-only board contract for the physical power key and one synchronous
// light-sleep cycle. Runtime and Guest services never access the board control
// mechanism directly.
class Power {
   public:
    virtual ~Power() = default;
    Power(const Power&) = delete;
    Power& operator=(const Power&) = delete;

    virtual void SetPowerButtonSink(PowerButtonSink sink, void* context) = 0;
    virtual void SetPowerOffButtonSink(PowerOffButtonSink sink, void* context) = 0;
    // Selects the action after the Host idle timeout; boards without a wake source
    // must use power off or disable the timeout.
    [[nodiscard]] virtual IdlePowerAction GetIdlePowerAction() const { return IdlePowerAction::kSleep; }

    // Enters light sleep and returns after a configured wake source fires. The
    // implementation restores the display hardware before returning, but keeps
    // the backlight off so HostController can perform the wake fade.
    [[nodiscard]] virtual std::expected<void, PowerError> EnterLowPower() = 0;

    // Terminal board action. Implementations keep pulsing/retrying rather than
    // returning to Host after a failed physical cut.
    [[noreturn]] virtual void PowerOff() = 0;

    // The power key held past the board's long-press level while awake. The Host answers
    // with its power menu. Boards whose key reports no hold leave this unimplemented, and
    // a hold is then just a press that ends when the key is released.
    virtual void SetPowerLongPressSink(PowerButtonSink sink, void* context) {
        (void)sink;
        (void)context;
    }
    // Whether a click of the power key while the screen fades back in is taken as the next
    // request, as it is on a phone. Only a board whose key tells that click apart from the
    // one that woke it asks for this; elsewhere the click is ignored until the fade is over,
    // as it always was.
    [[nodiscard]] virtual bool AcceptsPowerClickWhileWaking() const { return false; }

    // Called after the Host commits to a terminal transition, before App and
    // transport teardown. Boards can quiesce hardware that must stay off across reset.
    virtual void PrepareForShutdown() {}

    // Switches the board off for storage, with the battery cut off from the system so
    // that it keeps its charge until a supply or the power key is applied. Terminal like
    // PowerOff(); a board without a separate state for it powers off.
    [[noreturn]] virtual void EnterTransportMode() {
        PowerOff();
        // Not reached: a compiler cannot see through the virtual call that PowerOff()
        // never returns.
        std::abort();
    }

   protected:
    Power() = default;
};

}  // namespace micropixel::device

#endif
