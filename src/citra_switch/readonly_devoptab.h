// SPDX-FileCopyrightText: Azahar Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A read-only newlib device ("ums0:", "pc:") over a source of files that is not a file system
// newlib knows: a USB drive read through usb:hs on Switch 2, or a PC on the local network. The
// emulator then reads its games with fopen/fseeko/fread/stat/opendir as it reads the SD card.
// Anything that would write fails with EROFS.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace SwitchFrontend {

struct ReadOnlyEntry {
    std::string name;
    bool is_dir{};
    std::uint64_t size{};
};

// Paths given to a source start at its root: "/", "/3ds/Game.3ds". Each call returns 0 or an
// errno value. A source is called from several threads at once (the menu, the emulator) and
// keeps its own lock.
class ReadOnlySource {
public:
    virtual ~ReadOnlySource() = default;
    virtual int Stat(const std::string& path, bool& is_dir, std::uint64_t& size) = 0;
    virtual int Open(const std::string& path, void*& handle, std::uint64_t& size) = 0;
    virtual int Read(void* handle, std::uint64_t offset, void* out, std::size_t size) = 0;
    virtual void Close(void* handle) = 0;
    virtual int List(const std::string& path, std::vector<ReadOnlyEntry>& out) = 0;
};

// Each open file keeps `pieces` pieces of `piece` bytes read ahead, taken when first needed: a
// game's many small reads cost one request a piece. A read of a whole piece or more goes to the
// source as it is.
struct ReadCacheForm {
    std::size_t piece;
    std::size_t pieces;
};

// Adds the device `name` (without the colon). The source must outlive it.
bool RegisterReadOnlyDevice(const char* name, ReadOnlySource* source, ReadCacheForm cache);
void UnregisterReadOnlyDevice(const char* name);

// The part of a newlib path after the device's colon, made absolute and plain: "ums0:/a//b/./c/"
// is "/a/b/c", "pc:" is "/".
std::string NormalizeSourcePath(const char* path);

} // namespace SwitchFrontend
