// SPDX-FileCopyrightText: Azahar Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <dirent.h>
#include <fcntl.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include "citra_switch/readonly_devoptab.h"

// fseeko/ftello and stat's st_size carry a .3ds or .cci of more than 4 GiB.
static_assert(sizeof(off_t) == 8, "64-bit file offsets");

namespace SwitchFrontend {

namespace {

struct Device {
    std::string name;
    ReadOnlySource* source{};
    ReadCacheForm cache{};
    devoptab_t tab{};
};

struct Piece {
    std::uint64_t start = UINT64_MAX; // UINT64_MAX: holds nothing.
    std::size_t length{};
    std::uint64_t used{};
    std::unique_ptr<std::uint8_t[]> data;
};

struct OpenFile {
    Device* device{};
    void* handle{};
    std::uint64_t size{};
    std::uint64_t pos{};
    std::uint64_t clock{};
    std::vector<Piece> pieces;
    std::mutex mutex; // One file may be read from two threads.
};

// What newlib keeps for us in an open file and in an open folder: room for one pointer.
struct FileSlot {
    OpenFile* file;
};
struct DirState {
    std::vector<ReadOnlyEntry> entries;
    std::size_t next{};
};
struct DirSlot {
    DirState* dir;
};

Device* DeviceOf(const char* path) {
    const devoptab_t* tab = GetDeviceOpTab(path);
    return tab != nullptr ? static_cast<Device*>(tab->deviceData) : nullptr;
}

void FillStat(struct stat* st, bool is_dir, std::uint64_t size) {
    std::memset(st, 0, sizeof(*st));
    st->st_mode = is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    st->st_nlink = 1;
    st->st_size = static_cast<off_t>(size);
    st->st_blksize = 0x1000; // (newlib's FILE buffer; the read-ahead is ours)
    st->st_blocks = static_cast<blkcnt_t>((size + 511) / 512);
}

int Fail(struct _reent* r, int error) {
    r->_errno = error;
    return -1;
}

// size bytes at offset of the file, through its pieces.
int ReadAt(OpenFile& f, std::uint64_t offset, std::uint8_t* out, std::size_t size) {
    const std::size_t piece = f.device->cache.piece;
    if (piece == 0 || f.device->cache.pieces == 0 || size >= piece) {
        return f.device->source->Read(f.handle, offset, out, size);
    }
    if (f.pieces.empty()) {
        f.pieces.resize(f.device->cache.pieces);
    }
    while (size != 0) {
        const std::uint64_t start = offset / piece * piece;
        Piece* hit = nullptr;
        for (Piece& p : f.pieces) {
            if (p.start == start) {
                hit = &p;
                break;
            }
        }
        if (hit == nullptr) {
            hit =
                &*std::min_element(f.pieces.begin(), f.pieces.end(),
                                   [](const Piece& a, const Piece& b) { return a.used < b.used; });
            if (!hit->data) {
                hit->data = std::make_unique<std::uint8_t[]>(piece);
            }
            hit->start = UINT64_MAX;
            const std::size_t length =
                static_cast<std::size_t>(std::min<std::uint64_t>(piece, f.size - start));
            if (const int error = f.device->source->Read(f.handle, start, hit->data.get(), length);
                error != 0) {
                return error;
            }
            hit->start = start;
            hit->length = length;
        }
        hit->used = ++f.clock;
        const std::size_t inside = static_cast<std::size_t>(offset - start);
        if (inside >= hit->length) {
            return EIO; // (the file is shorter than it said)
        }
        const std::size_t n = std::min(size, hit->length - inside);
        std::memcpy(out, hit->data.get() + inside, n);
        out += n;
        offset += n;
        size -= n;
    }
    return 0;
}

int OpenR(struct _reent* r, void* file_struct, const char* path, int flags, int) {
    auto* slot = static_cast<FileSlot*>(file_struct);
    slot->file = nullptr;
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND)) != 0) {
        return Fail(r, EROFS);
    }
    Device* device = DeviceOf(path);
    if (device == nullptr) {
        return Fail(r, ENODEV);
    }
    const std::string at = NormalizeSourcePath(path);
    bool is_dir = false;
    std::uint64_t size = 0;
    if (const int error = device->source->Stat(at, is_dir, size); error != 0) {
        return Fail(r, error);
    }
    if (is_dir) {
        return Fail(r, EISDIR);
    }
    void* handle = nullptr;
    if (const int error = device->source->Open(at, handle, size); error != 0) {
        return Fail(r, error);
    }
    auto* file = new OpenFile;
    file->device = device;
    file->handle = handle;
    file->size = size;
    slot->file = file;
    return 0;
}

int CloseR(struct _reent*, void* fd) {
    auto* slot = static_cast<FileSlot*>(fd);
    if (slot->file != nullptr) {
        slot->file->device->source->Close(slot->file->handle);
        delete slot->file;
        slot->file = nullptr;
    }
    return 0;
}

ssize_t WriteR(struct _reent* r, void*, const char*, size_t) {
    return Fail(r, EBADF);
}

ssize_t ReadR(struct _reent* r, void* fd, char* ptr, size_t len) {
    OpenFile* f = static_cast<FileSlot*>(fd)->file;
    if (f == nullptr) {
        return Fail(r, EBADF);
    }
    const std::lock_guard lock{f->mutex};
    if (f->pos >= f->size || len == 0) {
        return 0;
    }
    const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(len, f->size - f->pos));
    if (const int error = ReadAt(*f, f->pos, reinterpret_cast<std::uint8_t*>(ptr), n); error != 0) {
        return Fail(r, error);
    }
    f->pos += n;
    return static_cast<ssize_t>(n);
}

off_t SeekR(struct _reent* r, void* fd, off_t pos, int dir) {
    OpenFile* f = static_cast<FileSlot*>(fd)->file;
    if (f == nullptr) {
        return Fail(r, EBADF);
    }
    const std::lock_guard lock{f->mutex};
    off_t base = 0;
    switch (dir) {
    case SEEK_SET:
        break;
    case SEEK_CUR:
        base = static_cast<off_t>(f->pos);
        break;
    case SEEK_END:
        base = static_cast<off_t>(f->size);
        break;
    default:
        return Fail(r, EINVAL);
    }
    if ((pos < 0 && -pos > base)) {
        return Fail(r, EINVAL);
    }
    f->pos = static_cast<std::uint64_t>(base + pos);
    return static_cast<off_t>(f->pos);
}

int FstatR(struct _reent* r, void* fd, struct stat* st) {
    OpenFile* f = static_cast<FileSlot*>(fd)->file;
    if (f == nullptr) {
        return Fail(r, EBADF);
    }
    FillStat(st, false, f->size);
    return 0;
}

int StatR(struct _reent* r, const char* path, struct stat* st) {
    Device* device = DeviceOf(path);
    if (device == nullptr) {
        return Fail(r, ENODEV);
    }
    bool is_dir = false;
    std::uint64_t size = 0;
    if (const int error = device->source->Stat(NormalizeSourcePath(path), is_dir, size);
        error != 0) {
        return Fail(r, error);
    }
    FillStat(st, is_dir, size);
    return 0;
}

int ReadOnlyPath(struct _reent* r, const char*) {
    return Fail(r, EROFS);
}
int ReadOnlyLink(struct _reent* r, const char*, const char*) {
    return Fail(r, EROFS);
}
int ReadOnlyMode(struct _reent* r, const char*, int) {
    return Fail(r, EROFS);
}
int ReadOnlyChmod(struct _reent* r, const char*, mode_t) {
    return Fail(r, EROFS);
}
int ReadOnlyFchmod(struct _reent* r, void*, mode_t) {
    return Fail(r, EROFS);
}
int ReadOnlyTruncate(struct _reent* r, void*, off_t) {
    return Fail(r, EROFS);
}
int ReadOnlyUtimes(struct _reent* r, const char*, const struct timeval*) {
    return Fail(r, EROFS);
}
int FsyncR(struct _reent*, void*) {
    return 0;
}

DIR_ITER* DirOpenR(struct _reent* r, DIR_ITER* state, const char* path) {
    auto* slot = static_cast<DirSlot*>(state->dirStruct);
    slot->dir = nullptr;
    Device* device = DeviceOf(path);
    if (device == nullptr) {
        r->_errno = ENODEV;
        return nullptr;
    }
    auto dir = std::make_unique<DirState>();
    if (const int error = device->source->List(NormalizeSourcePath(path), dir->entries);
        error != 0) {
        r->_errno = error;
        return nullptr;
    }
    slot->dir = dir.release();
    return state;
}

int DirResetR(struct _reent* r, DIR_ITER* state) {
    DirState* dir = static_cast<DirSlot*>(state->dirStruct)->dir;
    if (dir == nullptr) {
        return Fail(r, EBADF);
    }
    dir->next = 0;
    return 0;
}

int DirNextR(struct _reent* r, DIR_ITER* state, char* filename, struct stat* st) {
    DirState* dir = static_cast<DirSlot*>(state->dirStruct)->dir;
    if (dir == nullptr) {
        return Fail(r, EBADF);
    }
    // Names longer than a dirent holds are passed over rather than cut short.
    while (dir->next < dir->entries.size() && dir->entries[dir->next].name.size() > NAME_MAX) {
        ++dir->next;
    }
    if (dir->next >= dir->entries.size()) {
        return Fail(r, ENOENT);
    }
    const ReadOnlyEntry& entry = dir->entries[dir->next++];
    std::memcpy(filename, entry.name.c_str(), entry.name.size() + 1);
    if (st != nullptr) {
        FillStat(st, entry.is_dir, entry.size);
    }
    return 0;
}

int DirCloseR(struct _reent*, DIR_ITER* state) {
    auto* slot = static_cast<DirSlot*>(state->dirStruct);
    delete slot->dir;
    slot->dir = nullptr;
    return 0;
}

int StatvfsR(struct _reent*, const char*, struct statvfs* buf) {
    std::memset(buf, 0, sizeof(*buf));
    buf->f_bsize = 0x1000;
    buf->f_frsize = 0x1000;
    buf->f_flag = ST_RDONLY | ST_NOSUID;
    buf->f_namemax = NAME_MAX;
    return 0;
}

} // namespace

std::string NormalizeSourcePath(const char* path) {
    const char* colon = std::strchr(path, ':');
    const char* at = colon != nullptr ? colon + 1 : path;
    std::vector<std::string> names;
    while (*at != '\0') {
        while (*at == '/') {
            ++at;
        }
        const char* end = at;
        while (*end != '\0' && *end != '/') {
            ++end;
        }
        const std::string name{at, end};
        if (name == "..") {
            if (!names.empty()) {
                names.pop_back();
            }
        } else if (!name.empty() && name != ".") {
            names.push_back(name);
        }
        at = end;
    }
    std::string out;
    for (const std::string& name : names) {
        out += '/';
        out += name;
    }
    return out.empty() ? std::string{"/"} : out;
}

bool RegisterReadOnlyDevice(const char* name, ReadOnlySource* source, ReadCacheForm cache) {
    if (FindDevice((std::string{name} + ':').c_str()) >= 0) {
        return true;
    }
    // Never freed: an open file keeps pointing at its device.
    auto* device = new Device;
    device->name = name;
    device->source = source;
    device->cache = cache;
    devoptab_t& tab = device->tab;
    tab.name = device->name.c_str();
    tab.structSize = sizeof(FileSlot);
    tab.open_r = OpenR;
    tab.close_r = CloseR;
    tab.write_r = WriteR;
    tab.read_r = ReadR;
    tab.seek_r = SeekR;
    tab.fstat_r = FstatR;
    tab.stat_r = StatR;
    tab.link_r = ReadOnlyLink;
    tab.unlink_r = ReadOnlyPath;
    tab.rename_r = ReadOnlyLink;
    tab.mkdir_r = ReadOnlyMode;
    tab.dirStateSize = sizeof(DirSlot);
    tab.diropen_r = DirOpenR;
    tab.dirreset_r = DirResetR;
    tab.dirnext_r = DirNextR;
    tab.dirclose_r = DirCloseR;
    tab.statvfs_r = StatvfsR;
    tab.ftruncate_r = ReadOnlyTruncate;
    tab.fsync_r = FsyncR;
    tab.deviceData = device;
    tab.chmod_r = ReadOnlyChmod;
    tab.fchmod_r = ReadOnlyFchmod;
    tab.rmdir_r = ReadOnlyPath;
    tab.lstat_r = StatR;
    tab.utimes_r = ReadOnlyUtimes;
    if (AddDevice(&tab) < 0) {
        delete device;
        return false;
    }
    return true;
}

void UnregisterReadOnlyDevice(const char* name) {
    RemoveDevice((std::string{name} + ':').c_str());
}

} // namespace SwitchFrontend
