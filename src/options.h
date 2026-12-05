#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

struct CameraOptions {
    int exposure = -6, gain = 32, white_balance = 4600;
    bool auto_exposure = false, auto_wb = false, auto_focus = false;
};

struct DriverValues {
    std::optional<long> exposure, gain, white_balance, focus;
    std::optional<bool> auto_exposure, auto_wb, auto_focus;
};

// Last backend set result per control; null when unsupported/skipped. Not a readback.
struct ApplyResult {
    std::optional<bool> exposure, gain, white_balance, focus;
};

struct SettingsSnapshot {
    CameraOptions requested;
    DriverValues observed;
    ApplyResult set_ok;
    std::string source;
    // Wall-clock bounds of the property poll, not the frame's exposure time.
    std::int64_t poll_begin_unix_us = 0, poll_end_unix_us = 0;
};

struct ControlRange {
    int min, max, step;
    bool driver_reported;
};

using ControlRanges = std::array<ControlRange, 3>;
// Historical device bounds (exposure, gain, white balance), not driver-reported ranges.
inline constexpr ControlRanges profile_ranges{{{-11, -2, 1, false}, {0, 255, 1, false}, {2800, 6500, 1, false}}};
