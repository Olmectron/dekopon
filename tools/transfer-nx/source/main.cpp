// SPDX-License-Identifier: GPL-2.0-or-later
//
// Toronja Transfer - moves files between a PC and the console's SD card over the local
// network, as fast as the card allows.
//
// A TCP server on port 28302 with a small protocol of its own (see README.md). The network and
// the card each have a thread, with a queue of a fixed number of blocks between them; the file
// is given its final size up front and written one block per write. When the queue is full the
// network thread stops reading, and the socket's own buffer is small, so the sender is held
// back by the connection itself and data comes in at one steady pace instead of in bursts.
// (The same receiver as nx2-flow's menu, which reached 81-84 MB/s with 1 MiB blocks, a queue
// of 8 and a 256 KiB socket buffer, where 2 MiB blocks and 1 MiB buffers gave 21-24 MB/s with
// the card idle most of the time.) The checksum (CRC-32) is computed here, on what actually
// went to or came from the card.
//
// A card of the FAT32 kind takes no file of 4 GiB or more: such a file is written as parts,
// "<name>.001", "<name>.002", ... when the whole file can't be made.
//
// Optional settings in sdmc:/switch/toronja-transfer.ini (key=value): block_kb, queue,
// rcvbuf_kb, kbps (a cap on the pace, 0 for none), split_mb (parts of this size always).
//
// Every step of the startup goes to sdmc:/switch/toronja-transfer.log, so that a failure
// can be read from the PC instead of off the screen.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <switch.h>
#include <zlib.h>

// The launcher's canvas (src/citra_switch, FreeType) or nx2-flow's (baked font): the Makefile's
// CANVAS picks the folder.
#include "ui_canvas.h"

using namespace SwitchFrontend::Ui;

namespace {

constexpr char kVersion[] = "1.1.0";
constexpr u16 kPort = 28302;
constexpr u32 kMagic = 0x31585454; // "TTX1"
constexpr char kLogPath[] = "sdmc:/switch/toronja-transfer.log";
constexpr char kIniPath[] = "sdmc:/switch/toronja-transfer.ini";

/// What can be tuned (toronja-transfer.ini). Out-of-range values are brought into range.
struct Tuning {
    int block_kb{1024}; // One write to the card: 64 to 4096.
    int queue{8};       // Blocks between the network and the card: 2 to 64.
    int kbps{0};        // The most taken from the network, KB a second; 0: no cap.
    int rcvbuf_kb{256}; // The socket's own buffer: 64 to 2048.
    int split_mb{0};    // Files over this many MB always go in parts of that size; 0: only
                        // when a file of 4 GiB or more can't be made whole.
};

Tuning g_tuning;
std::size_t g_block = 1 << 20;

enum Op : u8 {
    OpPing = 0,
    OpList = 1,
    OpPut = 2,
    OpGet = 3,
    OpDelete = 4,
    OpHash = 5,
    OpMkdir = 6,
};

// ----------------------------------------------------------------------------------- log

std::mutex g_log_mutex;
std::vector<std::string> g_lines; // The last few, for the screen.

void AddLine(const char* text, bool to_file, bool to_screen = true) {
    std::lock_guard lock{g_log_mutex};
    if (to_file) {
        if (FILE* file = std::fopen(kLogPath, "a")) {
            std::fprintf(file, "%s\n", text);
            std::fclose(file);
        }
    }
    if (to_screen) {
        g_lines.emplace_back(text);
        if (g_lines.size() > 12) {
            g_lines.erase(g_lines.begin());
        }
    }
}

/// To the screen and to the log file.
__attribute__((format(printf, 1, 2))) void Log(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    AddLine(text, true);
}

/// To the screen only: one line per file transferred, which would otherwise cost a write
/// to the card for each of a thousand small files.
__attribute__((format(printf, 1, 2))) void Say(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    AddLine(text, false);
}

/// To the log file only: the figures of a file, which are longer than a line of the screen.
__attribute__((format(printf, 1, 2))) void Note(const char* format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    AddLine(text, true, false);
}

// ------------------------------------------------------------------------- shared state

std::atomic<bool> g_quit{false};
std::atomic<u64> g_current_done{0};
std::atomic<u64> g_current_total{0};
std::atomic<u64> g_total_bytes{0};
std::atomic<u32> g_total_files{0};
std::atomic<bool> g_busy{false};
std::atomic<bool> g_connected{false};
std::atomic<int> g_queue_now{0};
std::atomic<int> g_client{-1}; // The connection being served: closing the app hangs it up.
std::mutex g_state_mutex;
std::string g_current_name;
std::string g_last_result;

void SetCurrent(const char* verb, const std::string& path, u64 total) {
    std::lock_guard lock{g_state_mutex};
    g_current_name = std::string{verb} + " " + path;
    g_current_done = 0;
    g_current_total = total;
    g_busy = true;
}

// ----------------------------------------------------------------------------- blocks

/// The blocks that travel between the network thread and the card thread.
struct Block {
    u8* data{};
    std::size_t size{};
};

class Pipe {
public:
    bool Init(int count, std::size_t block_size) {
        for (int i = 0; i < count; ++i) {
            u8* memory = static_cast<u8*>(std::aligned_alloc(0x1000, block_size));
            if (memory == nullptr) {
                return false;
            }
            storage.push_back(memory);
        }
        return true;
    }

    void Reset() {
        std::lock_guard lock{mutex};
        free_blocks = storage;
        filled.clear();
        closed = false;
        aborted = false;
        most = 0;
        g_queue_now = 0;
    }

    /// An empty block to fill. Null once the other side has given up.
    u8* Acquire() {
        std::unique_lock lock{mutex};
        cv.wait(lock, [this] { return !free_blocks.empty() || aborted; });
        if (aborted) {
            return nullptr;
        }
        u8* block = free_blocks.back();
        free_blocks.pop_back();
        return block;
    }

    void Push(u8* data, std::size_t size) {
        {
            std::lock_guard lock{mutex};
            filled.push_back({data, size});
            most = std::max(most, static_cast<int>(filled.size()));
            g_queue_now = static_cast<int>(filled.size());
        }
        cv.notify_all();
    }

    /// No more blocks will be pushed.
    void Close() {
        {
            std::lock_guard lock{mutex};
            closed = true;
        }
        cv.notify_all();
    }

    /// Either side failed: wake everybody up.
    void Abort() {
        {
            std::lock_guard lock{mutex};
            aborted = true;
        }
        cv.notify_all();
    }

    bool Aborted() {
        std::lock_guard lock{mutex};
        return aborted;
    }

    /// The next filled block. False at the end, or when aborted.
    bool Pop(Block& out) {
        std::unique_lock lock{mutex};
        cv.wait(lock, [this] { return !filled.empty() || closed || aborted; });
        if (aborted || filled.empty()) {
            return false;
        }
        out = filled.front();
        filled.erase(filled.begin());
        g_queue_now = static_cast<int>(filled.size());
        return true;
    }

    void Release(u8* data) {
        {
            std::lock_guard lock{mutex};
            free_blocks.push_back(data);
        }
        cv.notify_all();
    }

    /// The most blocks that waited for the card at once since Reset.
    int Most() {
        std::lock_guard lock{mutex};
        return most;
    }

    int Count() const {
        return static_cast<int>(storage.size());
    }

private:
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<u8*> storage;
    std::vector<u8*> free_blocks;
    std::vector<Block> filled;
    bool closed{};
    bool aborted{};
    int most{};
};

Pipe g_pipe;

// ---------------------------------------------------------------------------- sockets

bool SendAll(int fd, const void* data, std::size_t size) {
    const u8* p = static_cast<const u8*>(data);
    while (size > 0) {
        const ssize_t sent = send(fd, p, size, 0);
        if (sent <= 0) {
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        p += sent;
        size -= static_cast<std::size_t>(sent);
    }
    return true;
}

bool RecvAll(int fd, void* data, std::size_t size) {
    u8* p = static_cast<u8*>(data);
    while (size > 0) {
        const ssize_t got = recv(fd, p, size, 0);
        if (got <= 0) {
            if (got < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        p += got;
        size -= static_cast<std::size_t>(got);
    }
    return true;
}

void TuneSocket(int fd) {
    // A small receive buffer on purpose: what the card hasn't taken is to wait in the sender,
    // not here, so that "held back" reaches the sender at once.
    int size = g_tuning.rcvbuf_kb * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    size = 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
}

void SetTimeouts(int fd, int seconds) {
    timeval tv{};
    tv.tv_sec = seconds;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/// A reply: status 0 and nothing else, or a status and the reason as text.
bool SendStatus(int fd, int error, const char* what = "") {
    if (error == 0) {
        const u8 ok = 0;
        return SendAll(fd, &ok, 1);
    }
    char text[256];
    std::snprintf(text, sizeof(text), "%s%s%s", what, *what ? ": " : "", std::strerror(error));
    const u16 length = static_cast<u16>(std::strlen(text));
    u8 head[3] = {1, static_cast<u8>(length), static_cast<u8>(length >> 8)};
    return SendAll(fd, head, 3) && SendAll(fd, text, length);
}

bool SendError(int fd, const char* text) {
    const u16 length = static_cast<u16>(std::strlen(text));
    u8 head[3] = {1, static_cast<u8>(length), static_cast<u8>(length >> 8)};
    return SendAll(fd, head, 3) && SendAll(fd, text, length);
}

// ------------------------------------------------------------------------------ files

/// "/switch/a.nro" as the client names it -> "sdmc:/switch/a.nro". Empty when not allowed.
std::string CardPath(const std::string& path) {
    if (path.empty() || path[0] != '/' || path.find("..") != std::string::npos ||
        path.find('\\') != std::string::npos || path.find(':') != std::string::npos) {
        return {};
    }
    std::string out = "sdmc:" + path;
    while (out.size() > 6 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

/// Creates every folder on the way to `path` (the last component too when `whole`).
void MakeFolders(const std::string& path, bool whole) {
    for (std::size_t i = 6; i < path.size(); ++i) { // Past "sdmc:/".
        if (path[i] == '/') {
            mkdir(path.substr(0, i).c_str(), 0777);
        }
    }
    if (whole) {
        mkdir(path.c_str(), 0777);
    }
}

bool WriteAll(int file, const u8* data, std::size_t size) {
    while (size > 0) {
        const ssize_t done = write(file, data, size);
        if (done <= 0) {
            return false;
        }
        data += done;
        size -= static_cast<std::size_t>(done);
    }
    return true;
}

// -------------------------------------------------------------------------- commands

bool DoPing(int fd) {
    u64 free_bytes = 0;
    u64 total_bytes = 0;
    struct statvfs info {};
    if (statvfs("sdmc:/", &info) == 0) {
        free_bytes = static_cast<u64>(info.f_bavail) * info.f_frsize;
        total_bytes = static_cast<u64>(info.f_blocks) * info.f_frsize;
    }
    char text[128];
#if defined(__SWITCH2__)
    const char* console = "switch2";
#else
    const char* console = "switch1";
#endif
    const int length = std::snprintf(text, sizeof(text), "Toronja Transfer %s %s", kVersion,
                                     console);
    const u16 size = static_cast<u16>(length);
    return SendStatus(fd, 0) && SendAll(fd, &free_bytes, 8) && SendAll(fd, &total_bytes, 8) &&
           SendAll(fd, &size, 2) && SendAll(fd, text, size);
}

bool DoList(int fd, const std::string& path) {
    const std::string dir_path = path == "sdmc:" ? "sdmc:/" : path;
    DIR* dir = opendir(dir_path.c_str());
    if (dir == nullptr) {
        return SendStatus(fd, errno, "opendir");
    }
    std::vector<u8> out;
    u32 count = 0;
    while (const dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        u8 type = entry->d_type == DT_DIR ? 1 : 0;
        u64 size = 0;
        u64 mtime = 0;
        struct stat info {};
        const std::string full = (dir_path.back() == '/' ? dir_path : dir_path + "/") + name;
        if (stat(full.c_str(), &info) == 0) {
            type = S_ISDIR(info.st_mode) ? 1 : 0;
            size = static_cast<u64>(info.st_size);
            mtime = static_cast<u64>(info.st_mtime);
        }
        const u16 length = static_cast<u16>(name.size());
        out.push_back(type);
        out.insert(out.end(), reinterpret_cast<u8*>(&size), reinterpret_cast<u8*>(&size) + 8);
        out.insert(out.end(), reinterpret_cast<u8*>(&mtime), reinterpret_cast<u8*>(&mtime) + 8);
        out.insert(out.end(), reinterpret_cast<const u8*>(&length),
                   reinterpret_cast<const u8*>(&length) + 2);
        out.insert(out.end(), name.begin(), name.begin() + length);
        ++count;
    }
    closedir(dir);
    const u32 bytes = static_cast<u32>(out.size());
    return SendStatus(fd, 0) && SendAll(fd, &count, 4) && SendAll(fd, &bytes, 4) &&
           SendAll(fd, out.data(), out.size());
}

// What a card of the FAT32 kind can't hold in one file, and the size of a part on such a card:
// the most under 4 GiB that is a whole number of the card's clusters, whatever their size.
constexpr u64 kTooLarge = 1ull << 32;
constexpr u64 kPartSize = 0xFFFF0000;
constexpr int kMostParts = 999;

/// A file received as parts: "<name>.001", "<name>.002", ... beside where the whole file would
/// be, each written as "<name>.001.ttpart" until all of them have arrived.
struct PartsOut {
    std::string path; // The whole file's.
    u64 size{};
    u64 part_size{};
    int count{}; // 0: the file is written whole, and nothing here is used.
    int file{-1};
    int at{};    // The part being written, from 0.
    u64 room{};  // What that part still takes.

    /// False (and count stays 0) when parts of this size aren't the way.
    bool Plan(const std::string& whole, u64 whole_size, u64 each) {
        const u64 parts = (whole_size + each - 1) / each;
        if (parts < 2 || parts > static_cast<u64>(kMostParts)) {
            return false;
        }
        path = whole;
        size = whole_size;
        part_size = each;
        count = static_cast<int>(parts);
        return true;
    }

    std::string Final(int k) const {
        char ending[16];
        std::snprintf(ending, sizeof(ending), ".%03d", k + 1);
        return path + ending;
    }
    std::string Arriving(int k) const {
        return Final(k) + ".ttpart";
    }
    u64 SizeOf(int k) const {
        return k + 1 < count ? part_size : size - part_size * static_cast<u64>(count - 1);
    }

    /// Every part made at its whole size, so that a card with no room says so before anything
    /// is sent. 0, or the error and what was being done.
    int Reserve(const char*& what) {
        for (int k = 0; k < count; ++k) {
            int error = 0;
            const int made = open(Arriving(k).c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (made < 0) {
                error = errno;
                what = "create";
            } else {
                if (ftruncate(made, static_cast<off_t>(SizeOf(k))) != 0) {
                    error = errno;
                    what = "reserve space";
                }
                if (close(made) != 0 && error == 0) {
                    error = errno;
                    what = "reserve space";
                }
            }
            if (error != 0) {
                Discard();
                return error;
            }
        }
        return 0;
    }

    /// The next bytes of the whole file, into the part they belong to (a block may end one
    /// part and begin the next).
    bool Write(const u8* data, std::size_t length) {
        while (length > 0) {
            if (room == 0) {
                if (file >= 0) {
                    const int closed = close(file);
                    file = -1;
                    ++at;
                    if (closed != 0) {
                        return false;
                    }
                }
                if (at >= count) {
                    errno = EFBIG;
                    return false;
                }
                file = open(Arriving(at).c_str(), O_WRONLY);
                if (file < 0) {
                    return false;
                }
                room = SizeOf(at);
            }
            const std::size_t now = static_cast<std::size_t>(std::min<u64>(length, room));
            if (!WriteAll(file, data, now)) {
                return false;
            }
            data += now;
            length -= now;
            room -= now;
        }
        return true;
    }

    /// 0, or the error.
    int Close() {
        if (file < 0) {
            return 0;
        }
        const int closed = close(file);
        file = -1;
        return closed == 0 ? 0 : errno != 0 ? errno : EIO;
    }

    void Discard() {
        for (int k = 0; k < count; ++k) {
            unlink(Arriving(k).c_str());
        }
    }

    /// The parts given their names, in place of what the file was before (whole, or the parts
    /// of an earlier time). 0, or the error (and then no part is left).
    int Commit() {
        unlink(path.c_str());
        for (int k = 0; k < count; ++k) {
            unlink(Final(k).c_str());
            if (rename(Arriving(k).c_str(), Final(k).c_str()) != 0) {
                const int error = errno;
                Discard();
                for (int done = 0; done < k; ++done) {
                    unlink(Final(done).c_str());
                }
                return error;
            }
        }
        for (int k = count; k < kMostParts && unlink(Final(k).c_str()) == 0; ++k) {
            // (parts left of a longer file of this name)
        }
        return 0;
    }
};

double SecondsOf(u64 ticks) {
    return armTicksToNs(ticks) / 1e9;
}

/// PC -> card. The network fills blocks on this thread; another thread writes them.
bool DoPut(int fd, const std::string& path, const std::string& shown) {
    u64 size = 0;
    if (!RecvAll(fd, &size, 8)) {
        return false;
    }
    MakeFolders(path, false);
    // Parts from the start only when the .ini asks for it. Otherwise the whole file is tried
    // first, and parts are what is done about a file of 4 GiB or more that the card won't
    // take whole (one of the FAT32 kind refuses it when it is made or given its size).
    PartsOut parts;
    if (g_tuning.split_mb > 0 && size > static_cast<u64>(g_tuning.split_mb) << 20) {
        parts.Plan(path, size, static_cast<u64>(g_tuning.split_mb) << 20);
    }
    const std::string part = path + ".ttpart";
    int file = -1;
    const u64 reserve_started = armGetSystemTick();
    if (parts.count == 0) {
        file = open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (file < 0) {
            const int error = errno;
            if (size < kTooLarge || !parts.Plan(path, size, kPartSize)) {
                SendStatus(fd, error, "create");
                return false; // The data that follows cannot be told from a command: hang up.
            }
        } else if (size > 0 && ftruncate(file, static_cast<off_t>(size)) != 0) {
            // The whole size at once: a file that grows block by block is what makes FAT slow.
            const int error = errno;
            close(file);
            unlink(part.c_str());
            file = -1;
            if (size < kTooLarge || !parts.Plan(path, size, kPartSize)) {
                SendStatus(fd, error, "reserve space");
                return false;
            }
        }
    }
    if (parts.count != 0) {
        const char* what = "";
        if (const int error = parts.Reserve(what); error != 0) {
            SendStatus(fd, error, what);
            return false;
        }
    }
    if (!SendStatus(fd, 0)) {
        if (parts.count != 0) {
            parts.Discard();
        } else {
            close(file);
            unlink(part.c_str());
        }
        return false;
    }

    SetCurrent("Receiving", shown, size);
    const u64 started = armGetSystemTick();
    const double reserve_ms = armTicksToNs(started - reserve_started) / 1e6;
    g_pipe.Reset();
    u32 crc = crc32(0, nullptr, 0);
    int write_error = 0;
    // What the card thread saw: how long the writes took, and the longest time that went by
    // with nothing written (waiting for the network counts: to whoever watches, it is a pause).
    struct Timing {
        u64 write_ticks{};
        u64 crc_ticks{};
        u64 starved_ticks{};
        u64 slowest_ticks{};
        u64 longest_gap_ticks{};
        u64 gap_at_ticks{};
        u32 blocks{};
        u32 over_100ms{};
        u32 over_500ms{};
        u32 over_2s{};
    } timing;
    std::thread writer{[&] {
        Block block;
        u64 last_written = started;
        for (;;) {
            const u64 t0 = armGetSystemTick();
            if (!g_pipe.Pop(block)) {
                break;
            }
            const u64 t1 = armGetSystemTick();
            crc = crc32(crc, block.data, static_cast<uInt>(block.size));
            const u64 t2 = armGetSystemTick();
            if (!(parts.count != 0 ? parts.Write(block.data, block.size)
                                   : WriteAll(file, block.data, block.size))) {
                write_error = errno != 0 ? errno : EIO;
                g_pipe.Abort();
                return;
            }
            const u64 t3 = armGetSystemTick();
            timing.starved_ticks += t1 - t0;
            timing.crc_ticks += t2 - t1;
            timing.write_ticks += t3 - t2;
            timing.slowest_ticks = std::max(timing.slowest_ticks, t3 - t2);
            if (t3 - last_written > timing.longest_gap_ticks) {
                timing.longest_gap_ticks = t3 - last_written;
                timing.gap_at_ticks = t3 - started;
            }
            last_written = t3;
            ++timing.blocks;
            const u64 ms = armTicksToNs(t3 - t2) / 1'000'000;
            timing.over_100ms += ms >= 100;
            timing.over_500ms += ms >= 500;
            timing.over_2s += ms >= 2000;
            g_current_done += block.size;
            g_pipe.Release(block.data);
        }
    }};

    // The network's side. With a cap, it is held to that pace from the first byte: what has
    // come in is never more than the time gone by allows, give or take a block.
    const double cap = g_tuning.kbps > 0 ? g_tuning.kbps * 1024.0 : 0.0;
    bool network_ok = true;
    u64 recv_ticks = 0;
    u64 blocked_ticks = 0;
    double paced_s = 0;
    u64 left = size;
    u64 taken = 0;
    while (left > 0) {
        const u64 t0 = armGetSystemTick();
        u8* block = g_pipe.Acquire();
        if (block == nullptr) {
            break;
        }
        const u64 t1 = armGetSystemTick();
        blocked_ticks += t1 - t0;
        const std::size_t want = static_cast<std::size_t>(std::min<u64>(left, g_block));
        std::size_t have = 0;
        while (have < want && network_ok) {
            if (g_quit) {
                network_ok = false;
                break;
            }
            if (cap > 0) {
                const double ahead =
                    static_cast<double>(taken) / cap - SecondsOf(armGetSystemTick() - started);
                if (ahead > 0.002) {
                    const double wait = std::min(ahead, 0.25);
                    svcSleepThread(static_cast<s64>(wait * 1e9));
                    paced_s += wait;
                    continue;
                }
            }
            // (with a cap, in pieces small enough for the pace to be even; without, as it comes)
            const std::size_t piece =
                cap > 0 ? std::min<std::size_t>(want - have, 64 * 1024) : want - have;
            const ssize_t got = recv(fd, block + have, piece, 0);
            if (got <= 0) {
                if (got < 0 && errno == EINTR) {
                    continue;
                }
                network_ok = false;
                break;
            }
            have += static_cast<std::size_t>(got);
            taken += static_cast<u64>(got);
        }
        recv_ticks += armGetSystemTick() - t1;
        if (!network_ok) {
            g_pipe.Abort();
            break;
        }
        g_pipe.Push(block, want);
        left -= want;
    }
    g_pipe.Close();
    writer.join();
    const bool failed = !network_ok || write_error != 0 || g_pipe.Aborted();
    const u64 close_started = armGetSystemTick();
    if (parts.count != 0) {
        if (const int error = parts.Close(); error != 0 && write_error == 0 && !failed) {
            write_error = error;
        }
    } else if (close(file) != 0 && write_error == 0 && !failed) {
        write_error = errno != 0 ? errno : EIO;
    }
    const double close_ms = armTicksToNs(armGetSystemTick() - close_started) / 1e6;
    g_busy = false;

    if (failed || write_error != 0) {
        if (parts.count != 0) {
            parts.Discard();
        } else {
            unlink(part.c_str());
        }
        if (write_error != 0) {
            Log("PUT %s: write failed (%s)", shown.c_str(), std::strerror(write_error));
            SendStatus(fd, write_error, "write");
        } else {
            Log("PUT %s: %s", shown.c_str(), g_quit ? "cancelled" : "connection lost");
        }
        return false;
    }
    if (parts.count != 0) {
        if (const int error = parts.Commit(); error != 0) {
            Log("PUT %s: rename failed (%s)", shown.c_str(), std::strerror(error));
            return SendStatus(fd, error, "rename");
        }
        Log("PUT %s: written as %d parts of %llu bytes, %s.001 and on", shown.c_str(),
            parts.count, static_cast<unsigned long long>(parts.part_size), shown.c_str());
    } else {
        unlink(path.c_str());
        if (rename(part.c_str(), path.c_str()) != 0) {
            const int error = errno;
            unlink(part.c_str());
            Log("PUT %s: rename failed (%s)", shown.c_str(), std::strerror(error));
            return SendStatus(fd, error, "rename");
        }
    }
    const double seconds = SecondsOf(armGetSystemTick() - started);
    const double mib = size / 1048576.0;
    const double mbps = seconds > 0 ? mib / seconds : 0;
    if (size >= 8u * 1024 * 1024) {
        // The lines to tune by: the short one on the screen, the whole of it in the file.
        Say("PUT %s: %.1f MiB in %.1f s, %.1f MB/s; longest pause %.2f s; queue at most %d of %d",
            shown.c_str(), mib, seconds, mbps, SecondsOf(timing.longest_gap_ticks), g_pipe.Most(),
            g_pipe.Count());
        Note("PUT %s: %.1f MiB in %.1f s, %.1f MB/s; longest time with nothing written %.2f s "
             "(at %.1f s); queue at most %d of %d",
             shown.c_str(), mib, seconds, mbps, SecondsOf(timing.longest_gap_ticks),
             SecondsOf(timing.gap_at_ticks), g_pipe.Most(), g_pipe.Count());
        const double writing = SecondsOf(timing.write_ticks);
        Note("  blocks of %d KB: %u writes, slowest %.0f ms, 100 ms or more: %u, 500 ms or more: "
             "%u, 2 s or more: %u; writing %.1f s (%.1f MB/s while writing), crc %.1f s, waiting "
             "for the network %.1f s",
             static_cast<int>(g_block / 1024), timing.blocks,
             SecondsOf(timing.slowest_ticks) * 1000, timing.over_100ms, timing.over_500ms,
             timing.over_2s, writing, writing > 0 ? mib / writing : 0,
             SecondsOf(timing.crc_ticks), SecondsOf(timing.starved_ticks));
        Note("  network: receiving %.1f s, held back by the queue %.1f s, held back by the cap "
             "%.1f s (%d KB/s); socket buffer %d KB; reserve %.0f ms, close %.0f ms",
             SecondsOf(recv_ticks) - paced_s, SecondsOf(blocked_ticks), paced_s, g_tuning.kbps,
             g_tuning.rcvbuf_kb, reserve_ms, close_ms);
    } else {
        Say("PUT %s: %llu bytes, %.1f MB/s", shown.c_str(), static_cast<unsigned long long>(size),
            mbps);
    }
    g_total_bytes += size;
    ++g_total_files;
    return SendStatus(fd, 0) && SendAll(fd, &crc, 4);
}

/// Card -> PC. A thread reads the card into blocks; this one sends them.
bool DoGet(int fd, const std::string& path, const std::string& shown, bool send_data) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) {
        return SendStatus(fd, errno, "stat");
    }
    if (S_ISDIR(info.st_mode)) {
        return SendError(fd, "is a folder");
    }
    const int file = open(path.c_str(), O_RDONLY);
    if (file < 0) {
        return SendStatus(fd, errno, "open");
    }
    const u64 size = static_cast<u64>(info.st_size);
    if (!SendStatus(fd, 0) || !SendAll(fd, &size, 8)) {
        close(file);
        return false;
    }

    SetCurrent(send_data ? "Sending" : "Checking", shown, size);
    const u64 started = armGetSystemTick();
    g_pipe.Reset();
    u32 crc = crc32(0, nullptr, 0);
    bool read_ok = true;
    std::thread reader{[&] {
        u64 left = size;
        while (left > 0) {
            u8* block = g_pipe.Acquire();
            if (block == nullptr) {
                return;
            }
            const std::size_t want = static_cast<std::size_t>(std::min<u64>(left, g_block));
            std::size_t have = 0;
            while (have < want) {
                const ssize_t got = read(file, block + have, want - have);
                if (got <= 0) {
                    read_ok = false;
                    g_pipe.Abort();
                    return;
                }
                have += static_cast<std::size_t>(got);
            }
            crc = crc32(crc, block, static_cast<uInt>(want));
            g_pipe.Push(block, want);
            left -= want;
        }
        g_pipe.Close();
    }};

    bool network_ok = true;
    Block block;
    while (g_pipe.Pop(block)) {
        if (send_data && !SendAll(fd, block.data, block.size)) {
            network_ok = false;
            g_pipe.Abort();
            break;
        }
        g_current_done += block.size;
        g_pipe.Release(block.data);
    }
    reader.join();
    close(file);
    g_busy = false;
    if (!network_ok || !read_ok) {
        Log("%s %s: %s", send_data ? "GET" : "HASH", shown.c_str(),
            read_ok ? "connection lost" : "read failed");
        return false; // The client was promised `size` bytes: all that is left is to hang up.
    }
    if (send_data) {
        const double seconds = armTicksToNs(armGetSystemTick() - started) / 1e9;
        const double mbps = seconds > 0 ? size / 1048576.0 / seconds : 0;
        Say("GET %s: %llu bytes, %.1f MB/s", shown.c_str(),
            static_cast<unsigned long long>(size), mbps);
        g_total_bytes += size;
        ++g_total_files;
    }
    return SendAll(fd, &crc, 4);
}

bool DoDelete(int fd, const std::string& path, const std::string& shown) {
    if (path == "sdmc:") {
        return SendError(fd, "not the whole card");
    }
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) {
        return SendStatus(fd, errno, "stat");
    }
    const int result = S_ISDIR(info.st_mode) ? rmdir(path.c_str()) : unlink(path.c_str());
    if (result != 0) {
        return SendStatus(fd, errno, S_ISDIR(info.st_mode) ? "rmdir" : "delete");
    }
    Say("DELETE %s", shown.c_str());
    return SendStatus(fd, 0);
}

/// One client, command after command, until it hangs up.
void Serve(int fd) {
    for (;;) {
        // Idle between commands: wait without a deadline, but notice the app closing.
        pollfd waiting{fd, POLLIN, 0};
        const int ready = poll(&waiting, 1, 200);
        if (g_quit) {
            return;
        }
        if (ready == 0) {
            continue;
        }
        if (ready < 0) {
            return;
        }
        u8 head[7];
        if (!RecvAll(fd, head, sizeof(head))) {
            return;
        }
        u32 magic;
        std::memcpy(&magic, head, 4);
        const u8 op = head[4];
        const u16 path_length = static_cast<u16>(head[5] | (head[6] << 8));
        if (magic != kMagic || path_length > 1024) {
            Log("Bad request, hanging up");
            return;
        }
        std::string shown(path_length, '\0');
        if (path_length > 0 && !RecvAll(fd, shown.data(), path_length)) {
            return;
        }
        if (op == OpPing) {
            if (!DoPing(fd)) {
                return;
            }
            continue;
        }
        const std::string path = CardPath(shown);
        if (path.empty()) {
            SendError(fd, "bad path");
            return; // A PUT's data may follow: hang up rather than read it as commands.
        }
        bool ok = false;
        switch (op) {
        case OpList:
            ok = DoList(fd, path);
            break;
        case OpPut:
            ok = DoPut(fd, path, shown);
            break;
        case OpGet:
            ok = DoGet(fd, path, shown, true);
            break;
        case OpHash:
            ok = DoGet(fd, path, shown, false);
            break;
        case OpDelete:
            ok = DoDelete(fd, path, shown);
            break;
        case OpMkdir:
            MakeFolders(path, true);
            ok = SendStatus(fd, 0);
            break;
        default:
            SendError(fd, "unknown command");
            break;
        }
        g_busy = false;
        if (!ok) {
            return;
        }
    }
}

void ServerThread() {
    int listener = -1;
    while (!g_quit) {
        if (listener < 0) {
            listener = socket(AF_INET, SOCK_STREAM, 0);
            if (listener < 0) {
                Log("socket() failed: %s", std::strerror(errno));
                svcSleepThread(1'000'000'000ULL);
                continue;
            }
            int yes = 1;
            setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
            TuneSocket(listener); // Accepted sockets inherit the buffer sizes.
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(kPort);
            addr.sin_addr.s_addr = INADDR_ANY;
            if (bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
                listen(listener, 2) != 0) {
                Log("bind/listen failed: %s", std::strerror(errno));
                close(listener);
                listener = -1;
                svcSleepThread(1'000'000'000ULL);
                continue;
            }
            Log("Listening on port %u (blocks of %d KB, a queue of %d, socket buffer %d KB)",
                kPort, g_tuning.block_kb, g_tuning.queue, g_tuning.rcvbuf_kb);
            if (g_tuning.kbps > 0) {
                Log("Pace capped at %d KB/s", g_tuning.kbps);
            }
            if (g_tuning.split_mb > 0) {
                Log("Files over %d MB are written in parts of that size", g_tuning.split_mb);
            }
        }
        pollfd waiting{listener, POLLIN, 0};
        const int ready = poll(&waiting, 1, 200);
        if (ready < 0 || (ready > 0 && (waiting.revents & (POLLERR | POLLHUP | POLLNVAL)))) {
            // The network went away under us (cable pulled, sleep): start over.
            close(listener);
            listener = -1;
            continue;
        }
        if (ready == 0) {
            continue;
        }
        sockaddr_in peer{};
        socklen_t peer_size = sizeof(peer);
        const int fd = accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_size);
        if (fd < 0) {
            continue;
        }
        TuneSocket(fd);
        SetTimeouts(fd, 30);
        int rcv = 0;
        int snd = 0;
        socklen_t length = sizeof(rcv);
        getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, &length);
        length = sizeof(snd);
        getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &snd, &length);
        Log("Client %s connected (rcvbuf %d, sndbuf %d)", inet_ntoa(peer.sin_addr), rcv, snd);
        g_connected = true;
        g_client = fd;
        Serve(fd);
        g_client = -1;
        g_connected = false;
        g_busy = false;
        close(fd);
        Log("Client disconnected");
    }
    if (listener >= 0) {
        close(listener);
    }
}

// ------------------------------------------------------------------------------ screen

std::string HumanSize(u64 bytes) {
    char text[32];
    if (bytes >= 1024ULL * 1024 * 1024) {
        std::snprintf(text, sizeof(text), "%.2f GB", bytes / 1073741824.0);
    } else if (bytes >= 1024 * 1024) {
        std::snprintf(text, sizeof(text), "%.1f MB", bytes / 1048576.0);
    } else {
        std::snprintf(text, sizeof(text), "%.1f KB", bytes / 1024.0);
    }
    return text;
}

void Draw(Canvas& canvas, Font& font, bool font_ready, double mbps) {
    canvas.Clear(kColBg);
    if (!font_ready) {
        // No system font: a bar still says that the app is alive, and how far along it is.
        canvas.FillRect(80, 340, 1120, 40, kColSurface);
        const u64 total = g_current_total;
        if (g_busy && total > 0) {
            canvas.FillRect(80, 340, static_cast<int>(1120 * g_current_done / total), 40,
                            kColAccent);
        }
        return;
    }
    canvas.FillRect(0, 0, kPanelW, 96, kColRail);
    font.Draw(canvas, 48, 62, "Toronja Transfer", 36, kColText);
    font.Draw(canvas, 370, 62, kVersion, 22, kColTextDim);

    char text[256];
    const u32 host = gethostid();
    if (host == 0 || host == htonl(INADDR_LOOPBACK)) {
        font.Draw(canvas, 48, 160, "No network. Connect the cable or Wi-Fi.", 28, kColError);
    } else {
        in_addr address{};
        address.s_addr = host;
        std::snprintf(text, sizeof(text), "%s : %u", inet_ntoa(address), kPort);
        font.Draw(canvas, 48, 160, text, 40, kColAccent);
        font.Draw(canvas, 48, 200,
                  g_connected ? "PC connected" : "Waiting for the PC  (python transferir.py ...)",
                  22, kColTextDim);
    }

    canvas.FillRoundRect(48, 232, 1184, 150, 12, kColSurface);
    if (g_busy) {
        std::string name;
        {
            std::lock_guard lock{g_state_mutex};
            name = g_current_name;
        }
        if (name.size() > 90) {
            name = name.substr(0, 40) + "..." + name.substr(name.size() - 47);
        }
        font.Draw(canvas, 72, 276, name, 22, kColText);
        const u64 done = g_current_done;
        const u64 total = g_current_total;
        canvas.FillRoundRect(72, 296, 1136, 20, 10, kColBadge);
        if (total > 0) {
            const int width = static_cast<int>(1136.0 * std::min(done, total) / total);
            if (width > 20) {
                canvas.FillRoundRect(72, 296, width, 20, 10, kColAccent);
            }
        }
        std::snprintf(text, sizeof(text), "%s / %s    %.1f MB/s    queue %d of %d",
                      HumanSize(done).c_str(), HumanSize(total).c_str(), mbps,
                      g_queue_now.load(), g_pipe.Count());
        font.Draw(canvas, 72, 356, text, 24, kColText);
    } else {
        std::snprintf(text, sizeof(text), "Idle.  %u files, %s this session",
                      g_total_files.load(), HumanSize(g_total_bytes).c_str());
        font.Draw(canvas, 72, 316, text, 24, kColTextDim);
    }

    std::vector<std::string> lines;
    {
        std::lock_guard lock{g_log_mutex};
        lines = g_lines;
    }
    int y = 420;
    for (std::size_t i = lines.size() > 9 ? lines.size() - 9 : 0; i < lines.size(); ++i) {
        std::string line = lines[i];
        if (line.size() > 110) {
            line.resize(110);
        }
        font.Draw(canvas, 48, y, line, 18, kColTextDim);
        y += 26;
    }
    canvas.FillRect(0, 668, kPanelW, 52, kColHintBar);
    font.Draw(canvas, 48, 702, "+  Exit        Keep this screen open while transferring", 20,
              kColTextDim);
}

/// Sockets as nx2-flow's menu has them: room for the receive buffer the .ini may ask for (up
/// to 2 MiB) and for sending a file back at a good pace; the stock ones if that is refused.
void StartSockets() {
    SocketInitConfig config = *socketGetDefaultInitConfig();
    config.tcp_tx_buf_size = 0x40000;
    config.tcp_rx_buf_size = 0x40000;
    config.tcp_tx_buf_max_size = 0x100000;
    config.tcp_rx_buf_max_size = 0x200000;
    Result result = socketInitialize(&config);
    if (R_SUCCEEDED(result)) {
        Log("Sockets: ok");
        return;
    }
    Log("Sockets: refused (0x%x), trying the defaults", result);
    result = socketInitializeDefault();
    Log("Sockets: defaults -> 0x%x", result);
}

/// toronja-transfer.ini, if there is one: "key=value" lines, '#' for comments.
void ReadTuning() {
    if (FILE* file = std::fopen(kIniPath, "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file)) {
            char key[64];
            int value = 0;
            if (line[0] == '#' || std::sscanf(line, " %63[a-z_] = %d", key, &value) != 2) {
                continue;
            }
            const std::string name = key;
            if (name == "block_kb") {
                g_tuning.block_kb = value;
            } else if (name == "queue") {
                g_tuning.queue = value;
            } else if (name == "kbps") {
                g_tuning.kbps = value;
            } else if (name == "rcvbuf_kb") {
                g_tuning.rcvbuf_kb = value;
            } else if (name == "split_mb") {
                g_tuning.split_mb = value;
            }
        }
        std::fclose(file);
        Log("Settings read from %s", kIniPath);
    }
    g_tuning.block_kb = std::clamp(g_tuning.block_kb, 64, 4096);
    g_tuning.queue = std::clamp(g_tuning.queue, 2, 64);
    g_tuning.kbps = std::max(0, g_tuning.kbps);
    g_tuning.rcvbuf_kb = std::clamp(g_tuning.rcvbuf_kb, 64, 2048);
    g_tuning.split_mb = std::clamp(g_tuning.split_mb, 0, 4095); // (a part of 4 GB is no part)
    g_block = static_cast<std::size_t>(g_tuning.block_kb) * 1024;
}

} // namespace

int main(int, char**) {
    unlink(kLogPath);
    Log("Toronja Transfer %s starting", kVersion);
    ReadTuning();
    StartSockets();

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    // A transfer of several gigabytes outlasts the screen timeout.
    appletSetAutoSleepDisabled(true);
    appletSetMediaPlaybackState(true);

    Canvas canvas;
    Font font;
    bool font_ready = false;
    ApplyTheme(false);
    if (R_SUCCEEDED(plInitialize(PlServiceType_User)) && font.InitLibrary()) {
        for (const PlSharedFontType type :
             {PlSharedFontType_Standard, PlSharedFontType_NintendoExt}) {
            PlFontData data{};
            if (R_SUCCEEDED(plGetSharedFontByType(&data, type))) {
                font.AddMemoryFace(data.address, data.size);
            }
        }
        font_ready = font.Valid();
    }
    Log("Font: %s", font_ready ? "ok" : "not available");

    Framebuffer fb{};
    const Result fb_result = framebufferCreate(&fb, nwindowGetDefault(), kPanelW, kPanelH,
                                               PIXEL_FORMAT_RGBA_8888, 2);
    const bool have_fb = R_SUCCEEDED(fb_result);
    if (have_fb) {
        framebufferMakeLinear(&fb);
    }
    Log("Framebuffer: 0x%x", fb_result);

    if (!g_pipe.Init(g_tuning.queue, g_block)) {
        Log("Out of memory for %d blocks of %d KB", g_tuning.queue, g_tuning.block_kb);
    }
    in_addr address{};
    address.s_addr = gethostid();
    Log("Address: %s", inet_ntoa(address));

    std::thread server{ServerThread};

    u64 last_done = 0;
    u64 last_tick = armGetSystemTick();
    double mbps = 0;
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) {
            break;
        }
        const u64 now = armGetSystemTick();
        const double elapsed = armTicksToNs(now - last_tick) / 1e9;
        if (elapsed >= 0.5) {
            const u64 done = g_current_done;
            mbps = done >= last_done ? (done - last_done) / 1048576.0 / elapsed : 0;
            last_done = done;
            last_tick = now;
        }
        if (have_fb) {
            Draw(canvas, font, font_ready, mbps);
            u32 stride = 0;
            u8* pixels = static_cast<u8*>(framebufferBegin(&fb, &stride));
            for (int y = 0; y < kPanelH; ++y) {
                std::memcpy(pixels + static_cast<std::size_t>(y) * stride,
                            canvas.Data() + static_cast<std::size_t>(y) * kPanelW,
                            kPanelW * sizeof(u32));
            }
            framebufferEnd(&fb);
        } else {
            svcSleepThread(16'000'000ULL);
        }
        // The picture is cheap to make, but the cores are better spent on the transfer.
        svcSleepThread(g_busy ? 80'000'000ULL : 30'000'000ULL);
    }

    g_quit = true;
    g_pipe.Abort();
    // A thread waiting on the connection would otherwise wait out its 30 s time limit.
    if (const int fd = g_client; fd >= 0) {
        shutdown(fd, SHUT_RDWR);
    }
    server.join();
    Log("Closing");
    if (have_fb) {
        framebufferClose(&fb);
    }
    appletSetMediaPlaybackState(false);
    appletSetAutoSleepDisabled(false);
    plExit();
    socketExit();
    return 0;
}
