// SPDX-FileCopyrightText: Azahar Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The NXN1 client is nx2-flow's menu/source/pc_switch.cpp (GPL-2.0-or-later), made a newlib
// device. The protocol, as nx2-flow companion and the kaiHEN fork's tools/net_image_server.py
// serve it:
//   request, 24 bytes: "NXN1", u32 operation, u64 offset, u32 size, u32 0 (little endian),
//                      then, for Open and List, size bytes of a path from the served folder's
//                      root ("/", "/3ds/Game.3ds")
//   reply, 16 bytes:   "NXN1", u32 status (0 good, 1 bad request, 2 not found, 3 read error),
//                      u64 size, then the data
//   Open (1):  the file becomes the connection's one open file; size is its length. A folder
//              of parts 00, 01, ... opens as one file.
//   Read (2):  size bytes (at most 1 MiB) at offset of the open file.
//   List (3):  a folder, a line an entry: "D name" or "F size name".
// One connection, one lock: a read of another file than the open one opens it again first.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "citra_switch/pc_storage.h"
#include "citra_switch/readonly_devoptab.h"

namespace SwitchFrontend {

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char* kDevice = "pc";
constexpr unsigned kDefaultPort = 28380;
constexpr std::uint32_t kOpen = 1, kRead = 2, kList = 3;
constexpr std::uint32_t kStatusNotFound = 2;
constexpr std::size_t kMaxRead = 1 << 20; // The server's largest read.
constexpr std::size_t kMaxPath = 0x300;   // The server's longest path.
constexpr std::uint64_t kMaxListing = 4u << 20;
// Reads ahead in pieces of 256 KiB, as nx2-flow and kaiHEN ask a PC for a game's data.
constexpr std::size_t kPiece = 0x40000;
constexpr std::size_t kPieces = 4;
constexpr int kConnectMs = 3000;
constexpr int kIoSeconds = 8;
constexpr int kTries = 3;
// After a PC that did not answer, the library's look-ups do not wait for it again this long.
constexpr auto kQuietAfterFailure = std::chrono::seconds{5};
constexpr auto kListingFresh = std::chrono::seconds{10};
constexpr int kBroken = -1; // The connection broke: dropped, and tried again.

struct Request {
    char magic[4];
    std::uint32_t operation;
    std::uint64_t offset;
    std::uint32_t size;
    std::uint32_t zero;
};
struct Reply {
    char magic[4];
    std::uint32_t status;
    std::uint64_t size;
};
static_assert(sizeof(Request) == 24 && sizeof(Reply) == 16, "NXN1 heads");

struct Listing {
    Clock::time_point at;
    std::vector<ReadOnlyEntry> entries;
};

struct PcFile {
    std::string path;
    std::uint64_t size;
};

std::mutex g_mutex; // Everything below.
bool g_on = false;
std::string g_address;
// --pc <address> (a launcher's): the PC used for this run, with the saved setting kept aside, so
// the settings page and config.ini still see and keep the user's own.
bool g_for_this_run = false;
bool g_saved_on = false;
std::string g_saved_address;
int g_fd = -1;
std::string g_open_path; // The file the PC has open for this connection.
bool g_failing = false;
Clock::time_point g_failed_at{};
std::string g_notice;
bool g_notice_pending = false;
bool g_ready = false;
std::map<std::string, Listing> g_listings;
std::atomic<bool> g_changed{false};

bool ParseAddress(const std::string& text, sockaddr_in& out) {
    const std::size_t colon = text.find(':');
    const std::string host = text.substr(0, colon);
    unsigned port = kDefaultPort;
    if (colon != std::string::npos) {
        const std::string digits = text.substr(colon + 1);
        if (digits.empty() || digits.size() > 5 ||
            !std::all_of(digits.begin(), digits.end(),
                         [](char c) { return c >= '0' && c <= '9'; })) {
            return false;
        }
        port = static_cast<unsigned>(std::atoi(digits.c_str()));
        if (port == 0 || port > 65535) {
            return false;
        }
    }
    in_addr address{};
    if (host.empty() || inet_pton(AF_INET, host.c_str(), &address) != 1) {
        return false;
    }
    // Games are read from the local network only.
    const std::uint32_t ip = ntohl(address.s_addr);
    const unsigned a = ip >> 24, b = (ip >> 16) & 0xff;
    if (!(a == 10 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31))) {
        return false;
    }
    std::memset(&out, 0, sizeof(out));
    out.sin_family = AF_INET;
    out.sin_port = htons(static_cast<std::uint16_t>(port));
    out.sin_addr = address;
    return true;
}

std::string Shown(const std::string& address) {
    return address.find(':') == std::string::npos ? address + ':' + std::to_string(kDefaultPort)
                                                  : address;
}

// A failure the menu is told of: once for a run of them.
void Notice(const std::string& why) {
    if (!g_failing) {
        g_notice = why;
        g_notice_pending = true;
    }
    g_failing = true;
    g_failed_at = Clock::now();
}

void Drop() {
    if (g_fd >= 0) {
        close(g_fd);
    }
    g_fd = -1;
    g_open_path.clear();
}

bool SendAll(const void* bytes, std::size_t size) {
    const char* at = static_cast<const char*>(bytes);
    while (size != 0) {
        const ssize_t n = send(g_fd, at, size, 0);
        if (n <= 0) {
            return false;
        }
        at += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

bool ReceiveAll(void* bytes, std::size_t size) {
    char* at = static_cast<char*>(bytes);
    while (size != 0) {
        const ssize_t n = recv(g_fd, at, size, 0);
        if (n <= 0) {
            return false;
        }
        at += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

// patient: a game's read, which tries even right after a failure.
int Connect(bool patient) {
    if (g_fd >= 0) {
        return 0;
    }
    if (!g_on) {
        return ENODEV;
    }
    sockaddr_in to{};
    if (!ParseAddress(g_address, to)) {
        Notice(g_address.empty()
                   ? std::string{"Set the PC's address: Settings > Library & Covers > PC Address"}
                   : "\"" + g_address + "\" isn't an address of a local network");
        return EINVAL;
    }
    if (!patient && g_failing && Clock::now() - g_failed_at < kQuietAfterFailure) {
        return EHOSTUNREACH;
    }
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        Notice("The console has no network to reach the PC");
        return ENETDOWN;
    }
    // Connected without blocking, so that a PC that isn't there costs seconds, not a minute.
    const int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int error = 0;
    if (connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) != 0) {
        error = errno;
        if (error == EINPROGRESS) {
            pollfd p{fd, POLLOUT, 0};
            error = ETIMEDOUT;
            if (poll(&p, 1, kConnectMs) == 1) {
                int result = 0;
                socklen_t length = sizeof(result);
                error =
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, &result, &length) == 0 ? result : errno;
            }
        }
    }
    if (error != 0) {
        close(fd);
        Notice("The PC at " + Shown(g_address) +
               " doesn't answer. Is it serving games (nx2-flow companion, or "
               "net_image_server.py) on the console's network?");
        return EHOSTUNREACH;
    }
    fcntl(fd, F_SETFL, flags);
    timeval wait{kIoSeconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
    int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    g_fd = fd;
    g_open_path.clear();
    g_failing = false;
    return 0;
}

// One request and its reply's head: 0, kBroken, or what the PC's status means.
int Exchange(std::uint32_t operation, std::uint64_t offset, std::uint32_t size,
             const std::string& path, Reply& reply) {
    Request request{};
    std::memcpy(request.magic, "NXN1", 4);
    request.operation = operation;
    request.offset = offset;
    request.size = size;
    if (!SendAll(&request, sizeof(request)) ||
        (!path.empty() && !SendAll(path.data(), path.size())) ||
        !ReceiveAll(&reply, sizeof(reply)) || std::memcmp(reply.magic, "NXN1", 4) != 0) {
        return kBroken;
    }
    if (reply.status != 0) {
        return reply.status == kStatusNotFound ? ENOENT : EIO;
    }
    return 0;
}

int OpenOnServer(const std::string& path, std::uint64_t& size) {
    if (path.size() > kMaxPath) {
        return ENAMETOOLONG;
    }
    g_open_path.clear(); // (the server lets the one before go, even when this one fails)
    Reply reply{};
    const int rc = Exchange(kOpen, 0, static_cast<std::uint32_t>(path.size()), path, reply);
    if (rc == 0) {
        g_open_path = path;
        size = reply.size;
    }
    return rc;
}

int ListOnServer(const std::string& path, std::vector<ReadOnlyEntry>& out) {
    if (path.size() > kMaxPath) {
        return ENAMETOOLONG;
    }
    Reply reply{};
    if (const int rc = Exchange(kList, 0, static_cast<std::uint32_t>(path.size()), path, reply);
        rc != 0) {
        return rc;
    }
    if (reply.size > kMaxListing) {
        return kBroken; // (its body can't be passed over)
    }
    std::string text(static_cast<std::size_t>(reply.size), '\0');
    if (!text.empty() && !ReceiveAll(text.data(), text.size())) {
        return kBroken;
    }
    out.clear();
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.size() > 2 && line[0] == 'D' && line[1] == ' ') {
            out.push_back({line.substr(2), true, 0});
        } else if (line.size() > 2 && line[0] == 'F' && line[1] == ' ') {
            const std::size_t space = line.find(' ', 2);
            if (space != std::string::npos && space + 1 < line.size()) {
                out.push_back(
                    {line.substr(space + 1), false, std::strtoull(line.c_str() + 2, nullptr, 10)});
            }
        }
    }
    return 0;
}

// Runs step on the connection, connecting first, and again on a new one if it broke.
template <typename Step>
int WithConnection(bool patient, Step&& step) {
    for (int attempt = 0; attempt < kTries; ++attempt) {
        if (attempt > 0 && patient) {
            std::this_thread::sleep_for(std::chrono::milliseconds{400 * attempt});
        }
        if (const int rc = Connect(patient || attempt > 0); rc != 0) {
            return rc;
        }
        const int rc = step();
        if (rc != kBroken) {
            return rc;
        }
        Drop();
    }
    Notice("The connection to the PC at " + Shown(g_address) + " broke");
    return EIO;
}

int GetListing(const std::string& path, bool cached_is_fine,
               const std::vector<ReadOnlyEntry>*& out) {
    if (cached_is_fine) {
        if (const auto it = g_listings.find(path);
            it != g_listings.end() && Clock::now() - it->second.at < kListingFresh) {
            out = &it->second.entries;
            return 0;
        }
    }
    std::vector<ReadOnlyEntry> entries;
    if (const int rc = WithConnection(false, [&] { return ListOnServer(path, entries); });
        rc != 0) {
        return rc;
    }
    if (g_listings.size() > 64) {
        g_listings.clear();
    }
    Listing& kept = g_listings[path];
    kept.at = Clock::now();
    kept.entries = std::move(entries);
    out = &kept.entries;
    return 0;
}

class PcSource final : public ReadOnlySource {
public:
    int Stat(const std::string& path, bool& is_dir, std::uint64_t& size) override {
        const std::lock_guard lock{g_mutex};
        if (!g_on) {
            return ENOENT; // (and "pc:" is not among the devices)
        }
        if (path == "/") {
            is_dir = true;
            size = 0;
            return 0;
        }
        // From the folder's listing, which a library scan has just read.
        const std::size_t slash = path.find_last_of('/');
        const std::string parent = slash == 0 ? std::string{"/"} : path.substr(0, slash);
        const std::string name = path.substr(slash + 1);
        const std::vector<ReadOnlyEntry>* entries = nullptr;
        if (const int rc = GetListing(parent, true, entries); rc != 0) {
            return rc;
        }
        for (const ReadOnlyEntry& entry : *entries) {
            if (entry.name == name) {
                is_dir = entry.is_dir;
                size = entry.size;
                return 0;
            }
        }
        return ENOENT;
    }

    int Open(const std::string& path, void*& handle, std::uint64_t& size) override {
        const std::lock_guard lock{g_mutex};
        if (!g_on) {
            return ENOENT;
        }
        std::uint64_t bytes = 0;
        if (const int rc = WithConnection(false, [&] { return OpenOnServer(path, bytes); });
            rc != 0) {
            return rc;
        }
        handle = new PcFile{path, bytes};
        size = bytes;
        return 0;
    }

    int Read(void* handle, std::uint64_t offset, void* out, std::size_t size) override {
        const auto* file = static_cast<PcFile*>(handle);
        auto* to = static_cast<char*>(out);
        const std::lock_guard lock{g_mutex};
        if (!g_on) {
            return EIO;
        }
        std::size_t done = 0;
        return WithConnection(true, [&] {
            if (g_open_path != file->path) {
                std::uint64_t again = 0;
                if (const int rc = OpenOnServer(file->path, again); rc != 0) {
                    return rc;
                }
                if (again != file->size) {
                    return EIO; // (the file changed on the PC)
                }
            }
            while (done < size) {
                const std::size_t chunk = std::min(size - done, kMaxRead);
                Reply reply{};
                if (const int rc = Exchange(kRead, offset + done, static_cast<std::uint32_t>(chunk),
                                            {}, reply);
                    rc != 0) {
                    return rc;
                }
                if (reply.size != chunk || !ReceiveAll(to + done, chunk)) {
                    return kBroken;
                }
                done += chunk;
            }
            return 0;
        });
    }

    void Close(void* handle) override {
        delete static_cast<PcFile*>(handle);
    }

    int List(const std::string& path, std::vector<ReadOnlyEntry>& out) override {
        const std::lock_guard lock{g_mutex};
        if (!g_on) {
            return ENOENT;
        }
        const std::vector<ReadOnlyEntry>* entries = nullptr;
        if (const int rc = GetListing(path, false, entries); rc != 0) {
            return rc;
        }
        out = *entries;
        return 0;
    }
};

PcSource g_source;

// Called with g_mutex held, after a setting changed.
void Changed() {
    Drop();
    g_listings.clear();
    g_failing = false;
    g_notice_pending = false;
    if (g_ready) {
        g_changed.store(true, std::memory_order_release);
    }
}

} // namespace

void InitPcStorage() {
    RegisterReadOnlyDevice(kDevice, &g_source, ReadCacheForm{kPiece, kPieces});
    const std::lock_guard lock{g_mutex};
    g_ready = true;
    g_changed.store(false, std::memory_order_release);
}

void ShutdownPcStorage() {
    UnregisterReadOnlyDevice(kDevice);
    const std::lock_guard lock{g_mutex};
    Drop();
    g_ready = false;
}

bool IsPcSourceOn() {
    const std::lock_guard lock{g_mutex};
    return g_for_this_run ? g_saved_on : g_on;
}

void SetPcSourceOn(bool on) {
    const std::lock_guard lock{g_mutex};
    if (g_for_this_run) {
        g_saved_on = on;
        return;
    }
    if (g_on != on) {
        g_on = on;
        Changed();
    }
}

std::string GetPcAddress() {
    const std::lock_guard lock{g_mutex};
    return g_for_this_run ? g_saved_address : g_address;
}

void SetPcAddress(const std::string& address) {
    std::string text = address;
    text.erase(
        std::remove_if(text.begin(), text.end(),
                       [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }),
        text.end());
    const std::lock_guard lock{g_mutex};
    if (g_for_this_run) {
        g_saved_address = std::move(text);
        return;
    }
    if (g_address != text) {
        g_address = std::move(text);
        Changed();
    }
}

void SetPcForThisRun(const std::string& address) {
    std::string text = address;
    text.erase(
        std::remove_if(text.begin(), text.end(),
                       [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }),
        text.end());
    const std::lock_guard lock{g_mutex};
    if (!g_for_this_run) {
        g_saved_on = g_on;
        g_saved_address = g_address;
        g_for_this_run = true;
    }
    g_on = true;
    g_address = std::move(text);
    Changed();
}

bool IsValidPcAddress(const std::string& address) {
    sockaddr_in to{};
    return ParseAddress(address, to);
}

bool TestPcConnection(std::string& why) {
    const std::lock_guard lock{g_mutex};
    if (!g_on) {
        why = "Turn on PC On The Network first";
        return false;
    }
    Drop();
    g_failing = false;
    g_notice_pending = false;
    const std::vector<ReadOnlyEntry>* entries = nullptr;
    const int rc = GetListing("/", false, entries);
    if (rc == 0) {
        return true;
    }
    why = g_notice_pending
              ? g_notice
              : std::string{"The PC at "} + Shown(g_address) + " answered, but isn't serving games";
    g_notice_pending = false;
    return false;
}

bool ConsumePcStorageNotice(std::string& why) {
    const std::lock_guard lock{g_mutex};
    if (!g_notice_pending) {
        return false;
    }
    g_notice_pending = false;
    why = g_notice;
    return true;
}

bool ConsumePcStorageChange() {
    return g_changed.exchange(false, std::memory_order_acq_rel);
}

} // namespace SwitchFrontend
