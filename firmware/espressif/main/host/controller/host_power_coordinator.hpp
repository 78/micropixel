#pragma once

#include <cstdint>

#include "device/contracts/power.hpp"

namespace micropixel::device {
class Power;
}

namespace micropixel::host_ui {
class SystemShell;
struct StatusLayerModel;
}  // namespace micropixel::host_ui

namespace micropixel::firmware {
class HostPowerStateMachine;
namespace remote_control {
class RemoteControlAgent;
}

namespace host_power {

[[nodiscard]] const char* ErrorText(device::PowerError error);
// How a shutdown sequence ends: the board is switched off, put away with its battery
// isolated, or restarted.
enum class ShutdownEnd : uint8_t {
    kPowerOff,
    kTransportMode,
    kRestart,
};
void FadeBrightness(host_ui::SystemShell& shell, uint8_t from, uint8_t to);
void RunBasicShutdown(host_ui::SystemShell& shell, device::Power& power, HostPowerStateMachine& power_state,
                      remote_control::RemoteControlAgent& remote_control);
// The same sequence for a choice of the power menu, which is made with the board awake
// and no power-off request pending. Does not return.
void RunBasicShutdownFor(host_ui::SystemShell& shell, device::Power& power, HostPowerStateMachine& power_state,
                         remote_control::RemoteControlAgent& remote_control, ShutdownEnd end);
void RunBasicPowerCycle(host_ui::SystemShell& shell, const host_ui::StatusLayerModel& status_model,
                        device::Power& power, HostPowerStateMachine& power_state,
                        remote_control::RemoteControlAgent* remote_control = nullptr);

}  // namespace host_power
}  // namespace micropixel::firmware
