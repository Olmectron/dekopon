// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf(palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace Common::Horizon {

// The sizes Toronja's windows use: handheld, and docked (1080p on both consoles).
inline constexpr std::uint32_t HandheldWidth = 1280;
inline constexpr std::uint32_t HandheldHeight = 720;
inline constexpr std::uint32_t DockedWidth = 1920;
inline constexpr std::uint32_t DockedHeight = 1080;

struct OutputSize {
    std::uint32_t width;
    std::uint32_t height;
};

bool IsDocked();

// 720p/1080p on Switch 1 or 1080p/up to 4K on Switch 2.
OutputSize GetOutputSize();

void ReleaseDisplayLayer(void* native_window);

bool SetNativeWindowSize(void* native_window, std::uint32_t width, std::uint32_t height);

bool GetNativeWindowSize(void* native_window, std::uint32_t& width, std::uint32_t& height);

} // namespace Common::Horizon
