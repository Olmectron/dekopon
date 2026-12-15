// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The screen before a game opened from an entry of its own, after 3ds-nx's launch screen
// (port/switch/launch_switch.cpp there): a few rows and a start button, drawn on the CPU into
// the window's own framebuffer, which is let go before the renderer takes the window.
//
// Its choices are the game's own settings (config/custom/<title id>.ini, the same file the
// in-game menu's per-game settings use), except the screen layout, which Toronja keeps for all
// games. Whether it shows at all is kept in config/launch/<title id>.txt.

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>

#include "citra_switch/config.h"
#include "citra_switch/launch_screen.h"
#include "citra_switch/menu.h"
#include "citra_switch/settings_registry.h"
#include "citra_switch/ui_canvas.h"

namespace SwitchFrontend {
namespace {

using namespace Ui;

const SettingEntry* FindByLabel(std::string_view label) {
    for (const SettingEntry& entry : Registry()) {
        if (entry.label != nullptr && label == entry.label) {
            return &entry;
        }
    }
    return nullptr;
}

// One row of the screen: a registry setting made the game's own, or the layout.
struct Row {
    const char* label;
    const SettingEntry* entry; // Null: the screen layout, or the "show at start" row.
};

enum RowKind { RowRenderer, RowResolution, RowLayout, RowFps, RowShow, RowStart, RowCount };

} // namespace

LaunchChoice RunLaunchScreen(PadState& pad, const std::string& rom) {
    u64 program_id = 0;
    std::string title;
    ReadRomInfo(rom, program_id, title);
    if (title.empty()) {
        const std::size_t slash = rom.find_last_of('/');
        title = slash == std::string::npos ? rom : rom.substr(slash + 1);
    }

    // (The controllers' first states take a few frames to arrive.)
    bool b_held = false;
    for (int i = 0; i < 6; ++i) {
        svcSleepThread(16'000'000ull);
        padUpdate(&pad);
        b_held |= (padGetButtons(&pad) & HidNpadButton_B) != 0;
    }
    bool show = GetLaunchScreenShown(program_id);
    if (!show && !b_held) {
        return LaunchChoice::Start;
    }

    Font* font = GetMenuFont();
    if (font == nullptr) {
        return LaunchChoice::Start;
    }

    // The game's own settings, so a change here is this game's alone.
    ApplyPerGameConfig(program_id);
    const SettingEntry* entries[RowCount] = {
        FindByLabel("Graphics API"), FindByLabel("Internal Resolution"), nullptr,
        FindByLabel("Show FPS Counter"), nullptr, nullptr};
    static constexpr const char* kLabels[RowCount] = {
        "Renderer", "Internal resolution", "Screen layout", "Show FPS", "Show this screen at start",
        ""};
    const auto step = [&](int row, int dir) {
        if (row == RowLayout) {
            const int count = GetScreenLayoutCount();
            const int current = std::max(0, GetSavedScreenLayout());
            SetSavedScreenLayout(((current + dir) % count + count) % count);
            return;
        }
        if (row == RowShow) {
            show = !show;
            return;
        }
        const SettingEntry* entry = entries[row];
        if (entry == nullptr || !entry->step) {
            return;
        }
        if (program_id != 0 && entry->IsOverridable() && !entry->IsOverridden()) {
            entry->set_global(false);
        }
        entry->step(dir);
    };
    const auto value = [&](int row) -> std::string {
        if (row == RowLayout) {
            const int index = GetSavedScreenLayout();
            return index < 0 ? "As last used" : GetScreenLayoutName(index);
        }
        if (row == RowShow) {
            return show ? "Yes" : "No (hold B at start)";
        }
        const SettingEntry* entry = entries[row];
        return entry != nullptr && entry->value ? entry->value() : "";
    };

    Framebuffer fb;
    if (R_FAILED(framebufferCreate(&fb, nwindowGetDefault(), kPanelW, kPanelH,
                                   PIXEL_FORMAT_RGBA_8888, 2))) {
        return LaunchChoice::Start;
    }
    framebufferMakeLinear(&fb);
    Canvas canvas;
    canvas.Resize(kPanelW, kPanelH);

    int sel = RowStart;
    LaunchChoice out = LaunchChoice::Start;
    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad);
        if (down & HidNpadButton_B) {
            out = LaunchChoice::Quit;
            break;
        }
        if (down & (HidNpadButton_Up | HidNpadButton_StickLUp)) {
            sel = sel == 0 ? RowStart : sel - 1;
        }
        if (down & (HidNpadButton_Down | HidNpadButton_StickLDown)) {
            sel = sel == RowStart ? 0 : sel + 1;
        }
        const int dir = (down & (HidNpadButton_Left | HidNpadButton_StickLLeft))    ? -1
                        : (down & (HidNpadButton_Right | HidNpadButton_StickLRight)) ? 1
                        : (down & HidNpadButton_A) && sel != RowStart                ? 1
                                                                                     : 0;
        if (dir != 0 && sel != RowStart) {
            step(sel, dir);
        }
        if ((down & HidNpadButton_Plus) || (sel == RowStart && (down & HidNpadButton_A))) {
            break;
        }

        // Draw.
        canvas.Clear(kColBg);
        canvas.FillRect(0, 0, kPanelW, 88, kColRail);
        font->Draw(canvas, 56, CenterBaseline(0, 88, 30),
                   font->Truncate(title, 30, kPanelW - 56 * 2 - 200), 30, kColText);
        const char* brand = "Toronja";
        font->Draw(canvas, kPanelW - 56 - font->Measure(brand, 20), CenterBaseline(0, 88, 20),
                   brand, 20, kColTextDim);
        constexpr int x = 160, w = 960, row_h = 58, top = 120, gap = 10;
        for (int r = 0; r < RowStart; ++r) {
            const int y = top + r * (row_h + gap);
            canvas.FillRoundRect(x, y, w, row_h, 12, r == sel ? kColSurfaceHi : kColSurface);
            if (r == sel) {
                canvas.FillRoundRect(x, y + 12, 6, row_h - 24, 3, kColAccent);
            }
            font->Draw(canvas, x + 28, CenterBaseline(y, row_h, 22), kLabels[r], 22,
                       r == sel ? kColText : kColTextDim);
            const std::string v = r == RowShow ? value(r) : "<  " + value(r) + "  >";
            font->Draw(canvas, x + w - 28 - font->Measure(v, 22), CenterBaseline(y, row_h, 22),
                       v, 22, r == RowRenderer ? kColAccent : kColText);
        }
        if (sel == RowRenderer) {
            const char* note = "Vulkan: the default. deko3d: dekopon's renderer, newer, may be "
                               "faster. Software: slow, but no GPU driver.";
            font->Draw(canvas, x, top + RowStart * (row_h + gap) + 6, note, 18, kColTextDim);
        }
        constexpr int bw = 360, bh = 64;
        const int by = top + RowStart * (row_h + gap) + 40;
        canvas.FillRoundRect((kPanelW - bw) / 2, by, bw, bh, 32,
                             sel == RowStart ? kColAccent : kColSurface);
        const char* start = "Start the game";
        font->Draw(canvas, (kPanelW - font->Measure(start, 24)) / 2, CenterBaseline(by, bh, 24),
                   start, 24, sel == RowStart ? kColOnAccent : kColText);
        canvas.FillRect(0, kPanelH - 48, kPanelW, 1, kColLine);
        font->Draw(canvas, 56, CenterBaseline(kPanelH - 48, 48, 18),
                   "Up/Down choose    Left/Right change    A / + start    B leave", 18,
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
    framebufferClose(&fb);

    if (out == LaunchChoice::Start && program_id != 0) {
        SavePerGameConfig();
        SetLaunchScreenShown(program_id, show);
        SaveConfig(); // The layout.
    }
    ClearPerGameConfig();
    return out;
}

} // namespace SwitchFrontend
