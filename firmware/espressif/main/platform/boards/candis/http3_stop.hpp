// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <mutex>

namespace micropixel::platform::candis {
// Shared only by the board's synchronous power cycle and HTTP/3 stop acknowledgments.
std::timed_mutex& Http3StopMutex();
}  // namespace micropixel::platform::candis
