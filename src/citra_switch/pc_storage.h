// SPDX-FileCopyrightText: Azahar Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Games read from a PC on the local network: the read-only device "pc:", over nx2-flow's NXN1
// protocol (TCP, port 28380 unless the address names another). The PC runs nx2-flow
// companion's Serve games, or tools/net_image_server.py of the nx2 fork of kaiHEN, serving a
// folder. A ROM folder set to "pc:/..." (Folders > Second ROM Folder, from the device list) is
// then read as any other.

#pragma once

#include <string>

namespace SwitchFrontend {

// Adds "pc:" (after the settings are read: it connects only when first used). The sockets are
// main()'s.
void InitPcStorage();
void ShutdownPcStorage();

// Settings > Library & Covers: "PC On The Network" (pc_games) and "PC Address" (pc_address).
bool IsPcSourceOn();
void SetPcSourceOn(bool on);
std::string GetPcAddress();
void SetPcAddress(const std::string& address);
/// The PC at this address for this run only, whatever the saved setting is (--pc, from a launcher
/// such as nx2-flow). The settings page and config.ini keep the saved one.
void SetPcForThisRun(const std::string& address);

// "a.b.c.d" or "a.b.c.d:port", an address of a private network (10/8, 172.16/12, 192.168/16).
bool IsValidPcAddress(const std::string& address);

// Connects again now and asks the PC for its folder's root. False with why.
bool TestPcConnection(std::string& why);

// The PC could not be reached (or broke off) since the last call, with why. Said once for a
// run of failures, not once a read.
bool ConsumePcStorageNotice(std::string& why);

// The address or the switch was changed since the last call: what "pc:" holds may have too.
bool ConsumePcStorageChange();

} // namespace SwitchFrontend
