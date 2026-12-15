// SPDX-FileCopyrightText: Azahar Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// USB mass storage on Switch 2. libusbhsfs does not know this console's usb:hs, so the drive is
// read with usb/ (usbms from nx2-flow: usb:hs in its Switch 2 form, SCSI Bulk-Only, FatFs
// read-only) and shown to the emulator as the read-only device "ums0:", the name libusbhsfs
// gives the first drive on Switch 1: a second ROM folder set on one console works on the other.
//
// A thread of its own takes the drive when usb:hs offers one, and lets it go when it is taken
// out. The emulator runs in this same process, so the drive stays open while a game is read
// from it; usb:hs is let go only on the way out (ShutdownUsbStorage), so that whatever runs
// next can open it (usb:hs gives one session).
//
// Its own translation unit: <switch.h> and the emulator's headers do not mix.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>
#include <switch.h>

#include "citra_switch/readonly_devoptab.h"
#include "citra_switch/usb/usbms.h"
#include "citra_switch/usb_storage.h"

namespace SwitchFrontend {

namespace {

constexpr const char* kDevice = "ums0";
// The read form: 4 KiB x 4 is the one known to work on Switch 2 (nx2-flow, kaiHEN's USB build).
// Larger ones (up to 64 KiB x 4) are faster on some drives but are still experiments there, and
// a failed transfer leaves the session taking no more until it is opened again.
constexpr u32 kUrbSize = 0x1000;
constexpr u32 kUrbs = 4;
// A drive may be offered a moment after usb:hs is opened: it is asked for again this long.
constexpr auto kOfferWindow = std::chrono::seconds{4};
constexpr auto kPoll = std::chrono::milliseconds{250};
// A drive that fails to be taken is offered again at once: tried this many times in a run.
constexpr int kMaxFailures = 3;
// SM: no session left. usb:hs gives one, and something else in this process (a kaiHEN that
// serves a game from the drive, a homebrew program that did not let it go) holds it.
constexpr Result kSmOutOfSessions = 0x615;

std::mutex g_mutex; // g_volumes, g_failure, g_log
std::vector<UsbVolume> g_volumes;
std::string g_failure;
std::FILE* g_log = nullptr;

std::atomic<bool> g_changed{false};
std::atomic<bool> g_failed{false};
std::atomic<bool> g_running{false};
std::atomic<bool> g_mounted{false};
// Changes whenever a drive is mounted or let go: a file opened on one drive is never read
// from another put in after it.
std::atomic<u32> g_generation{1};
std::thread g_thread;
bool g_initialized = false;
std::string g_error;
Result g_open_rc = 0;

Result OpenUsbHs(Service* out) {
    return g_open_rc = smGetService(out, "usb:hs");
}

// The drive's own words, for when it is not read: sdmc:/switch/toronja/log/usb.txt.
void Log(const char* line) {
    std::printf("usb: %s\n", line);
    const std::lock_guard lock{g_mutex};
    if (g_log == nullptr) {
        mkdir("sdmc:/switch", 0777);
        mkdir("sdmc:/switch/toronja", 0777);
        mkdir("sdmc:/switch/toronja/log", 0777);
        g_log = std::fopen("sdmc:/switch/toronja/log/usb.txt", "w");
    }
    if (g_log != nullptr) {
        std::fprintf(g_log, "%s\n", line);
        std::fflush(g_log);
    }
}

void Fail(const std::string& why) {
    Log(why.c_str());
    {
        const std::lock_guard lock{g_mutex};
        g_failure = why;
    }
    g_failed.store(true, std::memory_order_release);
}

std::string Trimmed(const char* text) {
    std::string out{text};
    while (!out.empty() && (out.back() == ' ' || out.back() == '\0')) {
        out.pop_back();
    }
    std::size_t start = 0;
    while (start < out.size() && out[start] == ' ') {
        ++start;
    }
    return out.substr(start);
}

std::string DriveLabel() {
    char label[128];
    if (usbms_label(label, sizeof(label)) == 0 && label[0] != '\0') {
        return label;
    }
    const UsbmsInfo* info = usbms_info();
    std::string name = Trimmed(info->vendor);
    const std::string product = Trimmed(info->product);
    if (!product.empty()) {
        name += name.empty() ? product : " " + product;
    }
    return name.empty() ? std::string{"USB drive"} : name;
}

void SetVolumes(std::vector<UsbVolume> volumes) {
    {
        const std::lock_guard lock{g_mutex};
        g_volumes = std::move(volumes);
    }
    g_changed.store(true, std::memory_order_release);
}

// Takes the drive usb:hs offers. False when there was none, or it failed (then usb:hs is
// opened again, only to hear of the next one).
bool TryMount(int& failures) {
    int attach = usbms_attach(kUrbSize, kUrbs);
    if (attach == USBMS_NO_DRIVE) {
        return false;
    }
    if (attach == 0 && usbms_mount() == 0) {
        usbms_changed(); // (what taking the drive signalled itself)
        g_generation.fetch_add(1, std::memory_order_acq_rel);
        g_mounted.store(true, std::memory_order_release);
        const UsbmsInfo* info = usbms_info();
        char line[200];
        std::snprintf(line, sizeof(line),
                      "mounted: %.8s %.16s %04x:%04x, %u blocks of %u, fs %u, reads %ux%u KiB",
                      info->vendor, info->product, info->vid, info->pid, info->block_count,
                      info->block_size, info->fs_type, info->urbs, info->urb_size >> 10);
        Log(line);
        SetVolumes({UsbVolume{std::string{kDevice} + ":/", DriveLabel()}});
        return true;
    }
    ++failures;
    const std::string why = usbms_error();
    Fail("The USB drive couldn't be read" + (why.empty() ? std::string{} : ": " + why) +
         " (FAT32 or exFAT only)");
    usbms_close();
    if (usbms_open(OpenUsbHs, Log, 0) != 0) {
        Log("usb:hs could not be opened again: no more drives this run");
        g_running.store(false, std::memory_order_release);
    }
    usbms_changed();
    return false;
}

// Whether the drive in use still answers (usb:hs also signals another drive put in beside it).
bool DriveAnswers() {
    const u32 block = usbms_info()->block_size;
    if (block == 0 || block > 0x4000) {
        return false;
    }
    std::vector<unsigned char> buf(block);
    return usbms_read_blocks(0, 1, buf.data()) == 0;
}

void LetGo() {
    g_generation.fetch_add(1, std::memory_order_acq_rel);
    g_mounted.store(false, std::memory_order_release);
    usbms_close();
    SetVolumes({});
}

void WatchThread() {
    int failures = 0;
    auto offered_until = std::chrono::steady_clock::now() + kOfferWindow;
    bool ask = true;
    while (g_running.load(std::memory_order_acquire)) {
        const auto now = std::chrono::steady_clock::now();
        if (!g_mounted.load(std::memory_order_acquire)) {
            const bool changed = usbms_changed() != 0;
            if ((ask || changed || now < offered_until) && failures < kMaxFailures) {
                if (changed) {
                    Log("usb:hs: a drive was offered or let go");
                }
                ask = false;
                TryMount(failures);
            }
        } else if (usbms_changed() && !DriveAnswers()) {
            Log("the drive was taken out");
            LetGo();
            if (usbms_open(OpenUsbHs, Log, 0) != 0) {
                Log("usb:hs could not be opened again: no more drives this run");
                break;
            }
            usbms_changed();
            offered_until = std::chrono::steady_clock::now() + kOfferWindow;
        }
        std::this_thread::sleep_for(kPoll);
    }
}

// ums0: over the mounted volume.
class UsbSource final : public ReadOnlySource {
public:
    int Stat(const std::string& path, bool& is_dir, std::uint64_t& size) override {
        int dir = 0;
        u64 bytes = 0;
        if (!g_mounted.load(std::memory_order_acquire) ||
            usbms_stat(path.c_str(), &dir, &bytes) != 0) {
            return ENOENT;
        }
        is_dir = dir != 0;
        size = bytes;
        return 0;
    }

    int Open(const std::string& path, void*& handle, std::uint64_t& size) override {
        const u32 generation = g_generation.load(std::memory_order_acquire);
        if (!g_mounted.load(std::memory_order_acquire)) {
            return ENOENT;
        }
        u64 bytes = 0;
        UsbmsFile* file = usbms_file_open(path.c_str(), &bytes);
        if (file == nullptr) {
            return ENOENT;
        }
        handle = new Handle{file, generation};
        size = bytes;
        return 0;
    }

    int Read(void* handle, std::uint64_t offset, void* out, std::size_t size) override {
        const auto* h = static_cast<Handle*>(handle);
        if (h->generation != g_generation.load(std::memory_order_acquire)) {
            return EIO; // (the drive it was opened on is gone)
        }
        return usbms_file_read(h->file, offset, out, size) == 0 ? 0 : EIO;
    }

    void Close(void* handle) override {
        auto* h = static_cast<Handle*>(handle);
        usbms_file_close(h->file);
        delete h;
    }

    int List(const std::string& path, std::vector<ReadOnlyEntry>& out) override {
        if (!g_mounted.load(std::memory_order_acquire)) {
            return ENOENT;
        }
        const auto each = [](const char* name, int is_dir, u64 size, void* context) {
            static_cast<std::vector<ReadOnlyEntry>*>(context)->push_back(
                {name, is_dir != 0, size});
        };
        return usbms_list_plain(path.c_str(), each, &out) < 0 ? ENOENT : 0;
    }

private:
    struct Handle {
        UsbmsFile* file;
        u32 generation;
    };
};

UsbSource g_source;

} // namespace

bool InitUsbStorage() {
    if (g_initialized) {
        return true;
    }
    if (usbms_open(OpenUsbHs, Log, 0) != 0) {
        char message[200];
        if (g_open_rc == kSmOutOfSessions) {
            std::snprintf(message, sizeof(message),
                          "The USB drive is in use by another program (a kaiHEN that serves a "
                          "game from it?). Restart the console to use it here");
            Fail(message);
        } else {
            std::snprintf(message, sizeof(message), "USB storage unavailable (usb:hs 0x%08X)",
                          static_cast<unsigned>(g_open_rc));
            Log(message);
        }
        g_error = message;
        return false;
    }
    usbms_changed();
    // Small reads ahead: 64 KiB, four commands of the form above.
    RegisterReadOnlyDevice(kDevice, &g_source, ReadCacheForm{0x10000, 4});
    g_initialized = true;
    g_error.clear();
    g_running.store(true, std::memory_order_release);
    g_thread = std::thread{WatchThread};
    return true;
}

void ShutdownUsbStorage() {
    if (!g_initialized) {
        return;
    }
    g_running.store(false, std::memory_order_release);
    if (g_thread.joinable()) {
        g_thread.join();
    }
    UnregisterReadOnlyDevice(kDevice);
    LetGo();
    g_changed.store(false, std::memory_order_release);
    g_initialized = false;
    Log("let go");
    const std::lock_guard lock{g_mutex};
    if (g_log != nullptr) {
        std::fclose(g_log);
        g_log = nullptr;
    }
}

bool IsUsbStorageAvailable() {
    return g_initialized;
}

const std::string& UsbStorageError() {
    return g_error;
}

std::vector<UsbVolume> GetUsbVolumes() {
    const std::lock_guard lock{g_mutex};
    return g_volumes;
}

bool ConsumeUsbStorageChange() {
    return g_changed.exchange(false, std::memory_order_acq_rel);
}

bool ConsumeUsbStorageFailure(std::string& why) {
    if (!g_failed.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    const std::lock_guard lock{g_mutex};
    why = g_failure;
    return true;
}

} // namespace SwitchFrontend
