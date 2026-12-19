// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// What ghost-wrds asks of ghost-idd, through the handle to the session's
// device TermService hands it (IWRdsProtocolConnection::OnDriverLoad).

#pragma once

#include <windows.h>
#include <winioctl.h>

#include <cstdint>

// Resize the session's monitor: GhostIddSize in, nothing out. The size is
// even, 320-8192 pixels a side (gdp-spec.md §7.2); anything else is
// STATUS_INVALID_PARAMETER.
#define IOCTL_GHOST_IDD_SET_SIZE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS)

struct GhostIddSize {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_hz;     // 0: 60
    uint32_t scale_percent;  // the monitor's DPI scale, 100-500; 0 keeps it, as
                             // an older ghost-wrds's, without it, does.
};

// The shortest GhostIddSize the driver takes: an older ghost-wrds's, without
// scale_percent.
constexpr size_t kGhostIddSizeMinLength = 3 * sizeof(uint32_t);

constexpr uint32_t kGhostIddMinSide = 320;
constexpr uint32_t kGhostIddMaxSide = 8192;
constexpr uint32_t kGhostIddMinScale = 100;
constexpr uint32_t kGhostIddMaxScale = 500;

inline bool ghost_idd_size_ok(uint32_t width, uint32_t height)
{
    return width % 2 == 0 && height % 2 == 0 && width >= kGhostIddMinSide && height >= kGhostIddMinSide &&
           width <= kGhostIddMaxSide && height <= kGhostIddMaxSide;
}
