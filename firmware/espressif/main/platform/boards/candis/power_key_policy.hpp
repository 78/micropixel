// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

namespace micropixel::platform::candis::power_key_policy {

// The power key of the Candis, reduced to what a unit test can run: the PMIC reports the
// press and the release as separate edges and a hold as its own event, so every action below
// follows from one rule, a press edge begins an operation and a release edge only ends it.
// Nothing here needs a guard window: the release of the press that put the board to sleep
// arrives before the sleep starts, and the release of the press that woke it is recognised
// as the end of a press that already acted.
enum class Phase : uint8_t {
    kAwake,     // screen on
    kSleeping,  // the screen is going off; presses here can only ask to wake again
    kStandby,   // screen off
};

enum class Event : uint8_t {
    kNone,
    kPress,     // PWRON pulled low
    kRelease,   // PWRON let go
    kLongHold,  // held past the PMIC's interrupt level
    kSupply,    // a USB supply was plugged in
};

enum class Action : uint8_t {
    kNone,
    kClick,      // a press released before the long-press level: the Host puts the board to sleep
    kLongPress,  // held to the level while awake: the Host shows its power menu
    kWake,       // ends the standby
};

struct State final {
    // A press is in progress. It stays set across a wake, so that the release of the press
    // that woke the board is known to be the end of that press.
    bool down{};
    // The press in progress has already acted (it woke the board, or it raised the long press),
    // so its release is not a click.
    bool consumed{};
    int64_t press_us{};
    // Pressed while the screen was going off: the board wakes again as soon as it is asleep,
    // which is what a quick second tap does on a phone.
    bool pending_wake{};
};

// One event for one phase. `now_us` is the time the event was read, `long_hold_us` the hold
// time of the PMIC's long-press interrupt, used so that a release right at the level is not
// mistaken for a click when the interrupt itself has not been read yet.
[[nodiscard]] constexpr Action OnEvent(State& state, Phase phase, Event event, int64_t now_us, int64_t long_hold_us) {
    switch (event) {
        case Event::kSupply:
            return phase == Phase::kStandby ? Action::kWake : Action::kNone;
        case Event::kPress:
            if (state.down) {
                return Action::kNone;
            }
            state.down = true;
            state.consumed = false;
            state.press_us = now_us;
            if (phase == Phase::kStandby) {
                state.consumed = true;
                return Action::kWake;
            }
            if (phase == Phase::kSleeping) {
                state.consumed = true;
                state.pending_wake = true;
            }
            return Action::kNone;
        case Event::kLongHold:
            if (!state.down || state.consumed) {
                return Action::kNone;
            }
            state.consumed = true;
            return phase == Phase::kAwake ? Action::kLongPress : Action::kNone;
        case Event::kRelease:
            if (!state.down) {
                // The press began before the key was watched, at power-on.
                return Action::kNone;
            }
            state.down = false;
            if (state.consumed || now_us - state.press_us >= long_hold_us) {
                return Action::kNone;
            }
            return phase == Phase::kAwake ? Action::kClick : Action::kNone;
        case Event::kNone:
            return Action::kNone;
    }
    return Action::kNone;
}

}  // namespace micropixel::platform::candis::power_key_policy
