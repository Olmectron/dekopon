// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string>
#include <switch.h>

namespace SwitchFrontend {

enum class LaunchChoice {
    Start, // Boot the game with the settings chosen.
    Quit,  // B: leave without starting.
};

/// The screen before a game that was opened straight from an entry of its own (a per-game NRO
/// or forwarder, or toronja.nro given the ROM as its argument), as the 3ds-nx ports have it:
/// renderer, internal resolution, screen layout and the frame-rate counter, kept as that game's
/// own settings. "Show at start: No" skips it from then on; holding B while the game starts
/// shows it again.
LaunchChoice RunLaunchScreen(PadState& pad, const std::string& rom);

} // namespace SwitchFrontend
