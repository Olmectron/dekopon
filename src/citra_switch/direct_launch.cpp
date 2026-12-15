// SPDX-FileCopyrightText: Azahar Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What a ROM given as the argument needs before it can boot, shown on a screen of the launch
// screen's look: drawn on the CPU into the window's own framebuffer, let go before the
// renderer takes the window.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>

#include "citra_switch/direct_launch.h"
#include "citra_switch/menu.h"
#include "citra_switch/menu_data.h"
#include "citra_switch/ui_canvas.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/string_util.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/fs/archive.h"

namespace SwitchFrontend {
namespace {

using namespace Ui;
using Clock = std::chrono::steady_clock;

// How long a drive may take to appear: libusbhsfs and usbms mount within a few seconds of start.
constexpr auto kUsbWait = std::chrono::seconds{15};

class StatusScreen {
public:
    explicit StatusScreen(std::string title_) : title{std::move(title_)} {}
    ~StatusScreen() {
        if (open) {
            framebufferClose(&fb);
        }
    }

    /// One frame: the line, and a bar when progress is 0..1.
    void Show(const std::string& line, float progress = -1.0f) {
        if (!Open()) {
            return;
        }
        canvas.Clear(kColBg);
        canvas.FillRect(0, 0, kPanelW, 88, kColRail);
        font->Draw(canvas, 56, CenterBaseline(0, 88, 30),
                   font->Truncate(title, 30, kPanelW - 56 * 2 - 200), 30, kColText);
        const char* brand = "Toronja";
        font->Draw(canvas, kPanelW - 56 - font->Measure(brand, 20), CenterBaseline(0, 88, 20),
                   brand, 20, kColTextDim);
        constexpr int x = 160, w = 960;
        font->Draw(canvas, x, 330, font->Truncate(line, 24, w), 24, kColText);
        if (progress >= 0.0f) {
            canvas.FillRoundRect(x, 370, w, 16, 8, kColSurface);
            const int done = std::clamp(static_cast<int>(w * progress), 0, w);
            if (done > 0) {
                canvas.FillRoundRect(x, 370, std::max(done, 16), 16, 8, kColAccent);
            }
        }
        canvas.FillRect(0, kPanelH - 48, kPanelW, 1, kColLine);
        font->Draw(canvas, 56, CenterBaseline(kPanelH - 48, 48, 18), "B  Leave", 18,
                   kColTextDim);

        u32 pitch = 0;
        auto* dst = static_cast<u8*>(framebufferBegin(&fb, &pitch));
        const u32* src = canvas.Data();
        for (int y = 0; y < kPanelH; ++y) {
            std::memcpy(dst + static_cast<std::size_t>(y) * pitch, src + y * kPanelW,
                        static_cast<std::size_t>(kPanelW) * 4);
        }
        framebufferEnd(&fb);
    }

    /// A reason there is nothing to start: shown until A, B or + (or 8 seconds).
    void Fail(PadState& pad, const std::string& line) {
        LOG_ERROR(Frontend, "Direct launch: {}", line);
        const auto until = Clock::now() + std::chrono::seconds{8};
        while (appletMainLoop() && Clock::now() < until) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) &
                (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus)) {
                break;
            }
            Show(line);
            svcSleepThread(33'000'000ull);
        }
    }

private:
    bool Open() {
        if (!tried) {
            tried = true;
            font = GetMenuFont();
            open = font != nullptr &&
                   R_SUCCEEDED(framebufferCreate(&fb, nwindowGetDefault(), kPanelW, kPanelH,
                                                 PIXEL_FORMAT_RGBA_8888, 2));
            if (open) {
                framebufferMakeLinear(&fb);
                canvas.Resize(kPanelW, kPanelH);
            }
        }
        return open;
    }

    std::string title;
    Framebuffer fb{};
    Canvas canvas;
    Font* font = nullptr;
    bool tried = false;
    bool open = false;
};

std::string LeafName(const std::string& path) {
    const std::size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string InstalledContent(std::uint64_t title_id) {
    const std::string path =
        Service::AM::GetTitleContentPath(Service::FS::MediaType::SDMC, title_id);
    return !path.empty() && FileUtil::Exists(path) ? path : std::string{};
}

} // namespace

std::string PrepareDirectLaunch(PadState& pad, const std::string& rom) {
    StatusScreen screen{LeafName(rom)};

    // A drive just put in, or one the console mounts after the program starts.
    if (rom.starts_with("ums") && !FileUtil::Exists(rom)) {
        const auto until = Clock::now() + kUsbWait;
        bool left = false;
        while (appletMainLoop() && Clock::now() < until && !FileUtil::Exists(rom)) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_B) {
                left = true;
                break;
            }
            screen.Show("Waiting for the USB drive...");
            svcSleepThread(100'000'000ull);
        }
        if (left) {
            return {};
        }
        if (!FileUtil::Exists(rom)) {
            screen.Fail(pad, "The USB drive with this game isn't connected, or can't be read");
            return {};
        }
    } else if (rom.starts_with("pc:")) {
        screen.Show("Asking the PC for the game...");
        if (!FileUtil::Exists(rom)) {
            screen.Fail(pad, "The PC doesn't answer, or doesn't serve this game");
            return {};
        }
    } else if (!rom.empty() && rom.find("://") == std::string::npos && !FileUtil::Exists(rom)) {
        screen.Fail(pad, "This game isn't there: " + rom);
        return {};
    }

    const std::string extension = Common::ToLower(rom.substr(std::min(rom.size(), rom.rfind('.'))));
    if (extension != ".cia" && extension != ".zcia") {
        return rom;
    }

    // A CIA: the title it installs, started from the emulated SD card.
    std::uint64_t title_id = 0;
    if (!ReadCiaTitleId(rom, title_id)) {
        screen.Fail(pad, "Not a CIA that can be read");
        return {};
    }
    if (std::string installed = InstalledContent(title_id); !installed.empty()) {
        LOG_INFO(Frontend, "Direct launch: {:016X} is installed, starting it", title_id);
        return installed;
    }
    auto last_frame = Clock::time_point{};
    const InstallResult result = InstallCia(rom, [&](std::size_t written, std::size_t total) {
        const auto now = Clock::now();
        if (now - last_frame < std::chrono::milliseconds{100}) {
            return;
        }
        last_frame = now;
        const float part = total != 0 ? static_cast<float>(written) / total : 0.0f;
        screen.Show("Installing... " + std::to_string(static_cast<int>(part * 100)) + "%", part);
    });
    if (result != InstallResult::Success) {
        screen.Fail(pad, InstallResultText(result));
        return {};
    }
    if ((title_id >> 32) != 0x00040000) {
        screen.Fail(pad, "Installed. It is an update or add-on content: start the game itself");
        return {};
    }
    std::string installed = InstalledContent(title_id);
    if (installed.empty()) {
        screen.Fail(pad, "Installed, but its program can't be found");
    }
    return installed;
}

} // namespace SwitchFrontend
