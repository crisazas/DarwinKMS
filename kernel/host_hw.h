// SPDX-License-Identifier: GPL-3.0-or-later
// Platform-agnostic Layer-1 client inside ikernel talking to the standalone
// host hardware daemon (oneos-ios-hw) over @darwinkms-hw.
#pragma once

#include <cstdint>
#include "../oneos/include/darwinkms_hw.h"

namespace idroid::host_hw {

// Queries host daemon capabilities and initial backlight/battery state.
// Returns false immediately if @darwinkms-hw is not running (e.g. non-root APK mode).
bool query_caps(DkmsCapsReply* out);

// Display backlight & panel power (delegated to host daemon).
void set_backlight(double norm, bool linear);
void set_panel_power(bool on);

// Battery telemetry read and push-event subscription (blocking read on dedicated fd).
bool read_battery(DkmsBatteryState* out);
int open_battery_stream(DkmsBatteryState* initial);
bool recv_battery_event(int fd, DkmsBatteryState* out);

// Starts a single pid-1 host thread subscribing to @darwinkms-hw battery events
// and forwarding them into upstream idroid::battery::report(). No-op if daemon absent.
void start_battery_feeder();

// Haptics / vibrator playback.
void play_vibrator(const DkmsVibStep* steps, uint32_t count, bool repeat);
void stop_vibrator(bool only_if_repeating = false);

// Reinitializes mutex/socket state cleanly in a forked child process.
void reset_after_fork();

}  // namespace idroid::host_hw
