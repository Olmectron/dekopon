// SPDX-FileCopyrightText: Azahar Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <switch.h>

namespace SwitchFrontend {

/// A ROM given as the argument (a game entry, a forwarder, or a launcher such as nx2-flow), made
/// ready to boot before the launch screen:
/// - on a USB drive (ums0:/...): waits for the drive to be mounted, with a line on the screen;
/// - a CIA: started from what is installed with its title ID, or installed first;
/// - on the PC (pc:/...): says when the PC can't be reached.
/// Returns the path to boot, or empty when there is nothing to start (the reason was shown).
std::string PrepareDirectLaunch(PadState& pad, const std::string& rom);

} // namespace SwitchFrontend
