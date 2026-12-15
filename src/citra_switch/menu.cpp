// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "citra_switch/banner3d.h"
#include "citra_switch/config.h"
#include "citra_switch/cover_share.h"
#include "citra_switch/covers.h"
#include "citra_switch/game_share.h"
#include "citra_switch/input.h"
#include "citra_switch/menu.h"
#include "citra_switch/menu_data.h"
#include "citra_switch/pc_storage.h"
#include "citra_switch/rail_icons.h"
#include "citra_switch/save_manager.h"
#include "citra_switch/settings_menu.h"
#include "citra_switch/ui_canvas.h"
#include "citra_switch/ui_sound.h"
#include "citra_switch/ui_views.h"
#include "citra_switch/updater.h"
#include "citra_switch/usb_storage.h"
#include "common/horizon_boost.h"

namespace SwitchFrontend {
namespace {

using namespace Ui;

// The canvas the menu lays itself out on.
int g_screen_w = kPanelW;
int g_screen_h = kPanelH;
int g_rotation = 0; // Degrees clockwise.

bool RotatedUpright() {
    return g_rotation == 90 || g_rotation == 270;
}

Font g_font;

// The console's shared fonts feed the launcher's text.
bool g_font_tried = false;

bool InitMenuFont() {
    if (g_font_tried) {
        return g_font.Valid();
    }
    g_font_tried = true;
    if (R_FAILED(plInitialize(PlServiceType_User)) || !g_font.InitLibrary()) {
        return false;
    }
    for (const PlSharedFontType type :
         {PlSharedFontType_Standard, PlSharedFontType_ChineseSimplified,
          PlSharedFontType_ExtChineseSimplified, PlSharedFontType_KO}) {
        PlFontData data{};
        if (R_SUCCEEDED(plGetSharedFontByType(&data, type))) {
            g_font.AddMemoryFace(data.address, data.size);
        }
    }
    return g_font.Valid();
}

void ShutdownMenuFont() {
    if (!g_font_tried) {
        return;
    }
    g_font.Shutdown();
    plExit();
    g_font_tried = false;
}


enum { DirUp = 1, DirDown = 2, DirLeft = 4, DirRight = 8 };

// A direction held repeats (nx2-flow's Repeat): at once, again after 0.38 s, then every
// 0.09 s. By the clock, not by frames, so a slow frame doesn't slow the cursor down.
struct Repeater {
    u64 next[4]{}; // Tick at which a held direction acts again; 0 while it is not held.

    // `pressed`: the directions newly pressed this frame, `held`: those held now (DirUp...).
    // Returns the directions that act this frame.
    u32 Step(u32 pressed, u32 held) {
        const u64 now = armGetSystemTick();
        const u64 first = armNsToTicks(380'000'000ULL), then = armNsToTicks(90'000'000ULL);
        u32 fired = 0;
        for (int d = 0; d < 4; ++d) {
            const u32 bit = 1u << d;
            if ((pressed & bit) || ((held & bit) && next[d] == 0)) {
                // Pressed, or held without a press being seen (a stick pushed over).
                next[d] = now + first;
                fired |= bit;
            } else if (!(held & bit)) {
                next[d] = 0;
            } else if (now >= next[d]) {
                // After a long frame the next one comes a step from now, not in a burst.
                next[d] = std::max(next[d] + then, now + then / 2);
                fired |= bit;
            }
        }
        return fired;
    }

    // A stick (or anything held without press events): its directions as held.
    u32 Step(bool up, bool down, bool left, bool right) {
        return Step(0, (up ? DirUp : 0) | (down ? DirDown : 0) | (left ? DirLeft : 0) |
                           (right ? DirRight : 0));
    }
};

u32 NavMask(const MenuDirections& d) {
    return (d.up ? DirUp : 0) | (d.down ? DirDown : 0) | (d.left ? DirLeft : 0) |
           (d.right ? DirRight : 0);
}

enum class Tab { Library, Install, Settings, Paths, Artic };

// Which pane the cursor lives in.
enum class Focus { Rail, Content };

// The options drawer: every page of the options screen, in sections. It takes the place the
// five-item rail and the row of settings tabs used to share.
enum class DrawerKind { Home, Header, Page, Settings };

struct DrawerEntry {
    const char* label;
    DrawerKind kind;
    Tab tab;
    Category category;
    bool advanced;
};

const std::vector<DrawerEntry>& DrawerEntries() {
    static const std::vector<DrawerEntry> entries = [] {
        std::vector<DrawerEntry> list;
        list.push_back({"Games", DrawerKind::Home, Tab::Library, Category::Count, false});
        list.push_back({"SETTINGS", DrawerKind::Header, Tab::Settings, Category::Count, false});
        for (int i = 0; i < NumCategories; ++i) {
            const auto page = static_cast<Category>(i);
            if (!IsAdvancedCategory(page)) {
                list.push_back({CategoryName(page), DrawerKind::Settings, Tab::Settings, page, false});
            }
        }
        list.push_back({"TOOLS", DrawerKind::Header, Tab::Settings, Category::Count, false});
        list.push_back({"Install Titles", DrawerKind::Page, Tab::Install, Category::Count, false});
        list.push_back({"Folders", DrawerKind::Page, Tab::Paths, Category::Count, false});
        list.push_back({"Artic Base", DrawerKind::Page, Tab::Artic, Category::Count, false});
        list.push_back({"ADVANCED", DrawerKind::Header, Tab::Settings, Category::Count, true});
        for (int i = 0; i < NumCategories; ++i) {
            const auto page = static_cast<Category>(i);
            if (IsAdvancedCategory(page)) {
                list.push_back({CategoryName(page), DrawerKind::Settings, Tab::Settings, page, true});
            }
        }
        return list;
    }();
    return entries;
}

std::vector<DrawerItem> DrawerItems() {
    std::vector<DrawerItem> items;
    for (const DrawerEntry& entry : DrawerEntries()) {
        items.push_back({entry.label, entry.kind == DrawerKind::Header, entry.advanced});
    }
    return items;
}

// The drawer entry that stands for what is on screen.
int DrawerIndexFor(Tab tab, Category page) {
    const auto& entries = DrawerEntries();
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const DrawerEntry& entry = entries[i];
        if (entry.kind == DrawerKind::Header || entry.tab != tab) {
            continue;
        }
        if (tab != Tab::Settings || entry.category == page) {
            return i;
        }
    }
    return 0;
}

constexpr int kDrawerListTop = 84; // Matches Ui::DrawDrawer.

// The entry under a touch at `y`, or -1.
int DrawerHitTest(int y, int scroll) {
    const std::vector<DrawerItem> items = DrawerItems();
    int top = kDrawerListTop - scroll;
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const int h = DrawerItemHeight(items[i]);
        if (y >= top && y < top + h && y >= kDrawerListTop) {
            return items[i].header ? -1 : i;
        }
        top += h;
    }
    return -1;
}

constexpr int kRailW = kDrawerW;
constexpr int kHeaderH = 64;
constexpr int kHintH = 44;
constexpr int kContentX = kRailW;
constexpr int kContentTop = kHeaderH;
int ContentW() {
    return g_screen_w - kRailW;
}

int ContentBottom() {
    return g_screen_h - kHintH;
}

constexpr int kTileW = 196;
constexpr int kTileH = 170;
constexpr int kTileGap = 16;
constexpr int kIconSize = 96;

std::string g_notice;
int g_notice_frames = 0;
bool g_notice_is_error = true;
bool g_auto_update_checked = false;

// ~4 seconds at 60fps.
constexpr int kNoticeFrames = 240;

void ShowNotice(const std::string& text, bool error) {
    g_notice = text;
    g_notice_frames = kNoticeFrames;
    g_notice_is_error = error;
}

std::string ToLowerAscii(std::string_view s) {
    std::string out{s};
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

// The Settings page strip, which sits between the header and the rows.
constexpr int kTabStripTop = kContentTop + 10;
constexpr int kTabStripH = 34;
constexpr int kTabPadX = 14;

// swkbd prompt for the text-valued settings rows.
std::optional<std::string> PromptSettingText(const char* header, const char* guide,
                                             const std::string& initial, int max_length) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) {
        return std::nullopt;
    }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, header);
    swkbdConfigSetGuideText(&kbd, guide);
    swkbdConfigSetInitialText(&kbd, initial.c_str());
    swkbdConfigSetStringLenMax(&kbd, max_length);
    // swkbd counts the limit in characters, which UTF-8 can take four bytes each of.
    std::vector<char> out(static_cast<std::size_t>(max_length) * 4 + 1, '\0');
    const Result rc = swkbdShow(&kbd, out.data(), out.size());
    swkbdClose(&kbd);
    if (R_FAILED(rc)) {
        return std::nullopt;
    }
    return std::string{out.data()};
}

// Rows on the Paths page.
enum PathRow { PathRowUserDir, PathRowRomsDir, PathRowRomsDir2, PathRowRecursive, PathRowCount };

constexpr int kPathRowH = 76;
constexpr int kPathToggleH = 52;
constexpr int kPathRowGap = 8;

int PathRowHeight(int row) {
    return row == PathRowRecursive ? kPathToggleH : kPathRowH;
}

int PathRowTop(int row) {
    int y = kContentTop + 16;
    for (int i = 0; i < row; ++i) {
        y += PathRowHeight(i) + kPathRowGap;
    }
    return y;
}

const char* PathRowLabel(int row) {
    switch (row) {
    case PathRowUserDir:
        return "Toronja Folder";
    case PathRowRomsDir:
        return "ROM Folder";
    case PathRowRomsDir2:
        return "Second ROM Folder";
    default:
        return "Scan Subfolders";
    }
}

enum ArticRow {
    ArticRowAddress,
    ArticRowConnect,
    ArticRowOld3ds,
    ArticRowNew3ds,
    ArticRowController,
    ArticRowCount,
};

// The country picker is the one modal list long enough to need paging.
constexpr int kCountryRows = 9;
constexpr int kCountryRowH = 40;

// Backup list inside the save manager panel.
constexpr int kSavesRows = 6;
constexpr int kSavesRowH = 34;

// The folder browser covers the whole screen, rail included.
constexpr int kBrowseTop = 108;
constexpr int kBrowseRowH = 44;
int BrowseRows() {
    return std::max(1, (ContentBottom() - kBrowseTop) / kBrowseRowH);
}

void DrawListScrollbar(Canvas& c, int track_x, int top, int visible_rows, int row_h, int count,
                       int scroll) {
    if (count <= visible_rows) {
        return;
    }
    const int track_h = visible_rows * row_h;
    c.FillRoundRect(track_x, top, 4, track_h, 2, kColRail);
    const int thumb_h = std::max(24, track_h * visible_rows / count);
    const int max_scroll = count - visible_rows;
    const int thumb_y = top + (track_h - thumb_h) * scroll / std::max(1, max_scroll);
    c.FillRoundRect(track_x, thumb_y, 4, thumb_h, 2, kColAccent);
}

// Where a hint row starts.
int HintX() {
    return g_screen_w >= kPanelW ? kContentX + 24 : 24;
}

// Draws a small button chip
int DrawHint(Canvas& canvas, int x, int y, const char* button, const char* label) {
    constexpr int chip_h = 26;
    const int letter_w = g_font.Measure(button, 18);
    const int chip_w = std::max(chip_h, letter_w + 16);
    canvas.FillRoundRect(x, y, chip_w, chip_h, chip_h / 2, kColBadge);
    g_font.Draw(canvas, x + (chip_w - letter_w) / 2, CenterBaseline(y, chip_h, 18), button, 18,
                kColText);
    const int label_x = x + chip_w + 8;
    const int label_w = g_font.Draw(canvas, label_x, CenterBaseline(y, chip_h, 18), label, 18,
                                    kColTextDim);
    return chip_w + 8 + label_w;
}

void DrawHeader(Canvas& canvas, std::string_view subtitle) {
    canvas.FillRect(kContentX, 0, ContentW(), kHeaderH, kColBg);
    g_font.Draw(canvas, kContentX + 24, CenterBaseline(0, kHeaderH, 28), "Toronja", 28, kColText);
#if defined(__SWITCH2__)
    g_font.Draw(canvas, kContentX + 24 + g_font.Measure("Toronja", 28) + 12,
                CenterBaseline(0, kHeaderH, 18), "for Switch 2", 18, kColTextDim);
#endif
    if (!subtitle.empty()) {
        const int sw = g_font.Measure(subtitle, 20);
        g_font.Draw(canvas, g_screen_w - 24 - sw, CenterBaseline(0, kHeaderH, 20), subtitle, 20,
                    kColTextDim);
    }
    canvas.FillRect(kContentX, kHeaderH - 1, ContentW(), 1, kColRail);
}

void DrawNotice(Canvas& canvas) {
    if (g_notice_frames <= 0 || g_notice.empty()) {
        return;
    }
    const int pad = 20;
    const int tw = g_font.Measure(g_notice, 18);
    const int w = tw + pad * 2;
    const int x = kContentX + (ContentW() - w) / 2;
    const int y = ContentBottom() - 52;
    canvas.FillRoundRect(x, y, w, 36, 10, g_notice_is_error ? kColError : kColAccentDim);
    g_font.Draw(canvas, x + pad, CenterBaseline(y, 36, 18), g_notice, 18, kColText);
}

void DrawTile(Canvas& canvas, const GameEntry& game, int x, int y, bool selected,
              bool content_focused) {
    if (selected && content_focused) {
        canvas.RoundBorder(x, y, kTileW, kTileH, 14, 3, kColAccent, kColSurfaceHi);
    } else if (selected) {
        // Selected but the cursor is on the rail
        canvas.RoundBorder(x, y, kTileW, kTileH, 14, 3, kColBadge, kColSurfaceHi);
    } else {
        canvas.FillRoundRect(x, y, kTileW, kTileH, 14, kColSurface);
    }

    const int icon_x = x + (kTileW - kIconSize) / 2;
    const int icon_y = y + 14;
    if (!game.icon.empty()) {
        canvas.BlitIcon(game.icon, game.icon_size, icon_x, icon_y, kIconSize);
    } else {
        // Placeholder plate with the file type initial.
        canvas.FillRoundRect(icon_x, icon_y, kIconSize, kIconSize, 10, kColBadge);
        const std::string letter = game.file_type.empty() ? "?" : game.file_type.substr(0, 1);
        const int lw = g_font.Measure(letter, 40);
        g_font.Draw(canvas, icon_x + (kIconSize - lw) / 2, CenterBaseline(icon_y, kIconSize, 40),
                    letter, 40, kColTextDim);
    }

    const int text_w = kTileW - 24;
    const std::string title = g_font.Truncate(game.title, 18, text_w);
    const int title_w = g_font.Measure(title, 18);
    g_font.Draw(canvas, x + (kTileW - title_w) / 2, icon_y + kIconSize + 24, title, 18, kColText);

    // File type, then a LOCKED marker for encrypted dumps and an SD marker for installed titles.
    const int badge_y = y + kTileH - 30;
    int badge_x = x + 12;
    if (!game.file_type.empty()) {
        const int bw = g_font.Measure(game.file_type, 14) + 14;
        canvas.FillRoundRect(badge_x, badge_y, bw, 20, 7, kColBadge);
        g_font.Draw(canvas, badge_x + 7, CenterBaseline(badge_y, 20, 14), game.file_type, 14,
                    kColTextDim);
        badge_x += bw + 6;
    }
    if (game.encrypted) {
        const int lw = g_font.Measure("LOCKED", 14) + 14;
        canvas.FillRoundRect(badge_x, badge_y, lw, 20, 7, kColAccentDim);
        g_font.Draw(canvas, badge_x + 7, CenterBaseline(badge_y, 20, 14), "LOCKED", 14, kColText);
        badge_x += lw + 6;
    }
    if (game.insertable && GetInsertedCartridge() == game.path) {
        const int lw = g_font.Measure("CART", 14) + 14;
        canvas.FillRoundRect(badge_x, badge_y, lw, 20, 7, kColAccentDim);
        g_font.Draw(canvas, badge_x + 7, CenterBaseline(badge_y, 20, 14), "CART", 14, kColText);
        badge_x += lw + 6;
    }
    if (game.installed) {
        const int lw = g_font.Measure("SD", 14) + 14;
        canvas.FillRoundRect(badge_x, badge_y, lw, 20, 7, kColAccentDim);
        g_font.Draw(canvas, badge_x + 7, CenterBaseline(badge_y, 20, 14), "SD", 14, kColText);
    }
}

void DrawEmptyLibrary(Canvas& canvas, const std::string& roms_dir) {
    const char* line1 = "No games found";
    const char* line2 = "Copy .3ds / .cci / .cxi / .3dsx files to";
    const std::string line3 = g_font.TruncateFront(roms_dir, 18, ContentW() - 48);
    const char* line4 = "or install a .cia from the Install tab";
    const int cx = kContentX + ContentW() / 2;
    const int top = (kContentTop + ContentBottom()) / 2 - 70;
    const int w1 = g_font.Measure(line1, 26);
    g_font.Draw(canvas, cx - w1 / 2, top, line1, 26, kColText);
    const int w2 = g_font.Measure(line2, 18);
    g_font.Draw(canvas, cx - w2 / 2, top + 36, line2, 18, kColTextDim);
    const int w3 = g_font.Measure(line3, 18);
    g_font.Draw(canvas, cx - w3 / 2, top + 60, line3, 18, kColAccent);
    const int w4 = g_font.Measure(line4, 18);
    g_font.Draw(canvas, cx - w4 / 2, top + 90, line4, 18, kColTextDim);
}

// Layout of the library grid
struct Grid {
    int cols{};
    int start_x{};
    int top{};
    int visible_rows{};
};

Grid ComputeGrid() {
    Grid g;
    const int avail = ContentW() - 48;
    g.cols = std::max(1, (avail + kTileGap) / (kTileW + kTileGap));
    const int used = g.cols * kTileW + (g.cols - 1) * kTileGap;
    g.start_x = kContentX + 24 + (avail - used) / 2;
    g.top = kContentTop + 20;
    g.visible_rows = std::max(1, (ContentBottom() - g.top) / (kTileH + kTileGap));
    return g;
}

// swkbd search prompt
std::string PromptSearch(const std::string& initial) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) {
        return initial;
    }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, "Search library");
    swkbdConfigSetGuideText(&kbd, "Game title");
    swkbdConfigSetInitialText(&kbd, initial.c_str());
    swkbdConfigSetStringLenMax(&kbd, 128);
    char out[256] = {};
    const Result rc = swkbdShow(&kbd, out, sizeof(out));
    swkbdClose(&kbd);
    return R_SUCCEEDED(rc) ? std::string{out} : initial;
}

std::optional<std::string> PromptArticAddress(const std::string& initial) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) {
        return std::nullopt;
    }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, "Artic server address");
    swkbdConfigSetGuideText(&kbd, "3DS IP address :port");
    swkbdConfigSetInitialText(&kbd, initial.c_str());
    swkbdConfigSetStringLenMax(&kbd, 255);
    char out[512] = {};
    const Result rc = swkbdShow(&kbd, out, sizeof(out));
    swkbdClose(&kbd);
    if (R_FAILED(rc)) {
        return std::nullopt;
    }
    std::string address{out};
    const auto first = std::find_if_not(address.begin(), address.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    });
    const auto last = std::find_if_not(address.rbegin(), address.rend(), [](unsigned char c) {
                          return std::isspace(c) != 0;
                      }).base();
    return first < last ? std::string(first, last) : std::string{};
}

bool IsValidArticAddress(const std::string& address) {
    if (address.empty() || address.find('/') != std::string::npos ||
        std::any_of(address.begin(), address.end(),
                    [](unsigned char c) { return std::isspace(c) != 0; })) {
        return false;
    }
    const std::size_t colon = address.find(':');
    const std::string host = address.substr(0, colon);
    if (host.empty() ||
        !std::all_of(host.begin(), host.end(), [](unsigned char c) {
            return std::isalnum(c) != 0 || c == '.' || c == '-' || c == '_';
        })) {
        return false;
    }
    if (colon == std::string::npos) {
        return true;
    }
    if (colon != address.rfind(':') || colon + 1 == address.size()) {
        return false;
    }
    const std::string port = address.substr(colon + 1);
    if (!std::all_of(port.begin(), port.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return false;
    }
    const unsigned long value = std::strtoul(port.c_str(), nullptr, 10);
    return value > 0 && value <= 0xFFFF;
}

std::string FormatTitleId(u64 program_id) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(program_id));
    return buf;
}

// Updates and DLC ride on a base title rather than standing alone, so they get the accent.
u32 KindBadgeColor(TitleKind kind) {
    switch (kind) {
    case TitleKind::Update:
    case TitleKind::AddOnContent:
        return kColAccentDim;
    default:
        return kColBadge;
    }
}

// The Install page lists the CIAs in one folder.
constexpr int kInstallHeaderH = 40;
constexpr int kInstallTop = kContentTop + kInstallHeaderH + 8;
constexpr int kInstallRowH = 46;
int InstallRows() {
    return std::max(1, (ContentBottom() - kInstallTop) / kInstallRowH);
}

// What is known about one library entry, a row each: the details panel lists them all, and
// the zoom beside the case (`brief`) leaves out the kind of title and a version nobody knows.
std::vector<FactRow> TitleFacts(const GameEntry& game, const TitleDetails& details, bool brief) {
    std::vector<FactRow> rows;
    const auto lit = [](bool on) { return on ? 1 : 2; };
    rows.push_back({"Title ID",
                    details.program_id == 0 ? std::string{"Unknown"}
                                            : FormatTitleId(details.program_id),
                    0});
    if (!brief) {
        rows.push_back({"Type", TitleKindName(details.kind), 0});
    }
    rows.push_back({brief ? "Format" : "Source",
                    game.installed ? "Installed on SD (" + game.file_type + ")"
                                   : "ROM file (" + game.file_type + ")",
                    0});
    if (!brief || details.has_base_version) {
        rows.push_back({"Version",
                        details.has_base_version ? FormatTitleVersion(details.base_version)
                                                 : std::string{"Unknown (no TMD)"},
                        lit(details.has_base_version)});
    }
    rows.push_back({"Update",
                    details.has_update ? FormatTitleVersion(details.update_version)
                                       : std::string{"Not installed"},
                    lit(details.has_update)});
    rows.push_back({"DLC",
                    details.has_dlc ? std::to_string(details.dlc_contents) +
                                          (details.dlc_contents == 1 ? " content" : " contents")
                                    : std::string{"Not installed"},
                    lit(details.has_dlc)});
    const bool customised = HasPerGameConfig(game.program_id);
    rows.push_back({"Settings", customised ? "Customised for this game" : "Global", lit(customised)});
    if (game.insertable) {
        const bool inserted = GetInsertedCartridge() == game.path;
        rows.push_back({"Cartridge", inserted ? "Inserted" : "Not inserted", lit(inserted)});
    }
    return rows;
}

// Modal panel listing what is installed alongside one library entry.
void DrawTitleDetails(Canvas& c, const GameEntry& game, const TitleDetails& details) {
    const int w = std::min(660, ContentW() - 48);
    constexpr int h = 420;
    const int x = kContentX + (ContentW() - w) / 2;
    const int y = kContentTop + (ContentBottom() - kContentTop - h) / 2;
    c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
    c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

    int ty = y + 22;
    g_font.Draw(c, x + 24, ty + 20, g_font.Truncate(game.title, 24, w - 48), 24, kColText);
    ty += 32;
    if (!game.publisher.empty()) {
        g_font.Draw(c, x + 24, ty + 18, g_font.Truncate(game.publisher, 18, w - 48), 18,
                    kColTextDim);
    }
    ty += 30;
    c.FillRect(x + 24, ty, w - 48, 1, kColRail);
    ty += 12;

    for (const FactRow& fact : TitleFacts(game, details, false)) {
        g_font.Draw(c, x + 24, ty + 18, fact.label, 18, kColTextDim);
        g_font.Draw(c, x + 190, ty + 18, g_font.Truncate(fact.value, 18, w - 214), 18,
                    fact.tone == 1 ? kColAccent : fact.tone == 2 ? kColTextDim : kColText);
        ty += 30;
    }
    const bool inserted = game.insertable && GetInsertedCartridge() == game.path;

    ty += 4;
    g_font.Draw(c, x + 24, ty + 16, g_font.TruncateFront(game.path, 16, w - 48), 16, kColTextDim);

    int hx = x + 24;
    const int hy = y + h - 38;
    if (game.insertable) {
        hx += DrawHint(c, hx, hy, "X", inserted ? "Eject Cartridge" : "Insert Cartridge") + 22;
    }
    if (game.program_id != 0) {
        hx += DrawHint(c, hx, hy, "Y", "Manage Saves") + 22;
        hx += DrawHint(c, hx, hy, "A", "Game Settings") + 22;
    }
    DrawHint(c, hx, hy, "B", "Close");
}

// A card of short pages flipped through with L/R. Carries the welcome tour on a first
// run and the release notes after an update.
struct InfoPage {
    std::string heading;
    std::vector<std::string> lines;
};

struct InfoCard {
    std::string title;
    std::vector<InfoPage> pages;
    int page = 0;
};

constexpr int kInfoBodySize = 18;
constexpr int kInfoLineH = 26;
constexpr int kInfoLines = 8;
constexpr int kInfoBodyTop = 112; // Baseline of the first body line.


int InfoCardW() {
    return std::min(720, g_screen_w - 48);
}

int InfoCardH() {
    return kInfoBodyTop + kInfoLines * kInfoLineH + 74;
}

int InfoCardTextW() {
    return InfoCardW() - 48;
}

std::vector<std::string> WrapText(const std::string& text, int max_w) {
    if (text.empty()) {
        return {std::string{}};
    }
    // Continuation lines of a bullet line up under its text rather than its dash.
    const std::string indent = text.rfind("- ", 0) == 0 ? "   " : "";
    std::vector<std::string> out;
    std::string line;
    std::size_t pos = 0;
    while (true) {
        const std::size_t space = text.find(' ', pos);
        const std::string word = text.substr(pos, space - pos);
        if (!word.empty()) {
            const std::string candidate = line.empty() ? word : line + ' ' + word;
            if (!line.empty() && g_font.Measure(candidate, kInfoBodySize) > max_w) {
                out.push_back(std::move(line));
                line = indent + word;
            } else {
                line = candidate;
            }
        }
        if (space == std::string::npos) {
            break;
        }
        pos = space + 1;
    }
    if (!line.empty()) {
        out.push_back(std::move(line));
    }
    for (std::string& wrapped : out) {
        wrapped = g_font.Truncate(wrapped, kInfoBodySize, max_w);
    }
    return out;
}

InfoPage MakeInfoPage(std::string heading, std::initializer_list<std::string> body, int max_w) {
    InfoPage page{std::move(heading), {}};
    for (const std::string& text : body) {
        for (std::string& line : WrapText(text, max_w)) {
            page.lines.push_back(std::move(line));
        }
    }
    return page;
}

// Release bodies are written in Markdown
std::string FlattenMarkdown(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
        line.remove_suffix(1);
    }
    std::size_t indent = 0;
    while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) {
        ++indent;
    }
    line.remove_prefix(indent);
    if (line.rfind("#", 0) == 0) {
        while (!line.empty() && line.front() == '#') {
            line.remove_prefix(1);
        }
        while (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
    }

    std::string out;
    if (!line.empty() && (line.front() == '*' || line.front() == '-' || line.front() == '+') &&
        line.size() > 1 && line[1] == ' ') {
        out = "- ";
        line.remove_prefix(2);
    }
    for (std::size_t i = 0; i < line.size();) {
        if (line.compare(i, 2, "**") == 0 || line.compare(i, 2, "__") == 0 ||
            line.compare(i, 2, "~~") == 0) {
            i += 2;
            continue;
        }
        if (line[i] == '`' || line[i] == '*' || line[i] == '_') {
            ++i;
            continue;
        }
        // "[text](url)" keeps only the text.
        if (line[i] == '[') {
            const std::size_t close = line.find(']', i);
            const std::size_t open = close == std::string_view::npos ? close : close + 1;
            if (open != std::string_view::npos && open < line.size() && line[open] == '(') {
                const std::size_t end = line.find(')', open);
                if (end != std::string_view::npos) {
                    out.append(line.substr(i + 1, close - i - 1));
                    i = end + 1;
                    continue;
                }
            }
        }
        out.push_back(line[i]);
        ++i;
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out == "-" ? std::string{} : out;
}

std::vector<InfoPage> PaginateNotes(const std::string& notes, const std::string& heading,
                                    int max_w) {
    std::vector<std::string> lines;
    bool last_blank = true; // Drops the leading and repeated blank lines Markdown leaves behind.
    std::size_t pos = 0;
    while (true) {
        const std::size_t newline = notes.find('\n', pos);
        const std::string flat =
            FlattenMarkdown(std::string_view{notes}.substr(pos, newline - pos));
        if (flat.empty()) {
            if (!last_blank) {
                lines.emplace_back();
                last_blank = true;
            }
        } else {
            for (std::string& line : WrapText(flat, max_w)) {
                lines.push_back(std::move(line));
            }
            last_blank = false;
        }
        if (newline == std::string::npos) {
            break;
        }
        pos = newline + 1;
    }

    std::vector<InfoPage> pages;
    InfoPage current;
    for (std::string& line : lines) {
        if (current.lines.empty() && line.empty()) {
            continue;
        }
        current.lines.push_back(std::move(line));
        if (static_cast<int>(current.lines.size()) == kInfoLines) {
            pages.push_back(std::move(current));
            current = {};
        }
    }
    while (!current.lines.empty() && current.lines.back().empty()) {
        current.lines.pop_back();
    }
    if (!current.lines.empty()) {
        pages.push_back(std::move(current));
    }
    if (!pages.empty()) {
        pages.front().heading = heading;
    }
    return pages;
}

// Shown only to somebody who has already been running an earlier build.
InfoPage MakeAboutPage(int max_w) {
    return MakeInfoPage("About Toronja",
                        {"Toronja is maintained by Olmectron.", "",
                         "It builds on Dekopon by PalindromicBreadLoaf, which in turn is "
                         "built on Azahar, the work of the Azahar Emulator Project and of "
                         "the Citra contributors before it.",
                         "", "Free software under the GNU GPL, version 2 or later."},
                        max_w);
}

InfoCard BuildWelcomeCard() {
    const int max_w = InfoCardTextW();
    const SwitchPaths& paths = GetPaths();
    InfoCard card;
    card.title = "Welcome to Toronja";
    card.pages.push_back(MakeInfoPage(
        "Your games",
        {"Toronja lists the games it finds in:", paths.roms_dir, "",
         "- 3DS, CCI, CXI, 3DSX, APP and CIA files are all recognised.",
         "- The Install tab installs CIAs to the emulated SD card.",
         "- The Paths tab moves that folder, adds a second one, and can scan subfolders."},
        max_w));
    card.pages.push_back(MakeInfoPage(
        "While a game runs",
        {"- Press + and - together to open the quick menu. Here you can access save states,"
         " cheats, amiibo, screen settings, and more.",
         "- Click the right stick to cycle through the screen layouts.",
         "- The touchscreen drives the bottom screen, and a stick or the gyro can drive it "
         "instead."},
        max_w));
    card.pages.push_back(MakeInfoPage(
        "Cheats, mods and textures",
        {"These live under " + paths.user_dir + ", keyed by Title ID:", "",
         "- cheats/<TITLE_ID>.txt", "- load/mods/<TITLE_ID>/", "- load/textures/<TITLE_ID>/", "",
         "Texture packs also need Custom Textures switched on in the quick/settings menu."},
        max_w));
    card.pages.push_back(MakeInfoPage(
        "Settings",
        {"- Graphics chooses the renderer, the resolution and the shader options.",
         "- Reset All Settings puts every setting back to its default, with or without the "
         "experimental async shader compilation.",
         "- General holds the update channel, Check for Updates and the release notes.", "",
         "Press A to start."},
        max_w));
    return card;
}

// What the menu does with the result of an update check. Only Silent runs without a modal.
enum class UpdateCheckKind {
    Silent,
    Manual,
    Notes,
};

class Menu {
public:
    MenuResult Run(PadState& pad) {
        pad_state = &pad;
        UiSound::Init();
        // Put a frame up before the ROM scan
        EnsureFramebuffer();
        ApplyRotation();
        DrawLoading();
        Present();
        Rescan();
        if (!g_auto_update_checked) {
            g_auto_update_checked = true;
            ShowStartupCard();
            BeginUpdateCheck(UpdateCheckKind::Silent);
        }
        while (appletMainLoop()) {
            padUpdate(&pad);
            ApplyRotation();
            // A tap on a dialog counts as the button it stands for.
            u64 down = padGetButtonsDown(&pad) | ModalTap();
            held = padGetButtons(&pad);
            stick_right = padGetStickPos(&pad, 1);
            stick_left = padGetStickPos(&pad, 0);
            PumpUpdater();

            if (const int serial = CoverShare::Serial(); serial != cover_share_serial) {
                cover_share_serial = serial;
                ShowNotice(CoverShare::Detail(), CoverShare::Failed());
            }

            if (!install_active && ConsumeUsbStorageChange()) {
                HandleUsbStorageChange();
            }
            if (std::string why; !install_active && ConsumeUsbStorageFailure(why)) {
                ShowNotice(why, true);
            }
            if (!install_active && ConsumePcStorageChange()) {
                HandlePcStorageChange();
            }
            if (std::string why; ConsumePcStorageNotice(why)) {
                ShowNotice(why, true);
            }

            // +/- together exits the app, but will not allow during an install.
            if (!install_active && !update_download_active &&
                (held & (HidNpadButton_Plus | HidNpadButton_Minus)) ==
                    (HidNpadButton_Plus | HidNpadButton_Minus)) {
                if (remap_open) {
                    CloseRemap();
                }
                Flush();
                return {MenuAction::Exit, {}};
            }

            HidAnalogStickState ls = padGetStickPos(&pad, 0);
            down |= PollRemote(ls);
            WatchLink();
            constexpr int dz = 12000;
            // Rotated separately so that the split below stays in menu space: under a rotated menu
            // a physical stick left is a menu up, and that still has to move the cursor.
            const MenuDirections dpad = RotateMenuDirections({
                .up = (down & HidNpadButton_Up) != 0,
                .down = (down & HidNpadButton_Down) != 0,
                .left = (down & HidNpadButton_Left) != 0,
                .right = (down & HidNpadButton_Right) != 0,
            });
            const MenuDirections dpad_held = RotateMenuDirections({
                .up = (held & HidNpadButton_Up) != 0,
                .down = (held & HidNpadButton_Down) != 0,
                .left = (held & HidNpadButton_Left) != 0,
                .right = (held & HidNpadButton_Right) != 0,
            });
            const MenuDirections stick = RotateMenuDirections({
                .up = ls.y > dz,
                .down = ls.y < -dz,
                .left = ls.x < -dz,
                .right = ls.x > dz,
            });
            // Rows that cycle a value take `dpad_nav`, so a stray nudge while scrolling with the
            // stick cannot change a setting. A d-pad button held repeats, as the stick does.
            const u32 dpad_nav = dpad_repeater.Step(NavMask(dpad), NavMask(dpad_held));
            const u32 nav =
                dpad_nav | repeater.Step(stick.up, stick.down, stick.left, stick.right);

            if (nav != 0) {
                UiSound::Play(UiSound::Kind::Move);
            }
            if (down & HidNpadButton_A) {
                UiSound::Play(UiSound::Kind::Select);
            } else if (down & HidNpadButton_B) {
                UiSound::Play(UiSound::Kind::Back);
            } else if (down & (HidNpadButton_L | HidNpadButton_R | HidNpadButton_X |
                               HidNpadButton_Y)) {
                UiSound::Play(UiSound::Kind::Page);
            }

            MenuResult result;
            bool done = false;
            if (info_sheet_open) {
                if (down & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_X |
                            HidNpadButton_StickR)) {
                    info_sheet_open = false;
                }
            } else if (info_card) {
                HandleInfoCard(down, nav);
            } else if (update_installed) {
                if (down & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus |
                            HidNpadButton_Minus)) {
                    QueueUpdatedRelaunch();
                    Flush();
                    return {MenuAction::Exit, {}};
                }
            } else if (update_download_active || UpdateModalOpen()) {
                // The worker is pumped above and its modal is drawn below.
            } else if (install_active) {
                PumpInstall();
            } else if (link_open) {
                HandleLink(down, nav);
            } else if (confirm) {
                HandleConfirm(down);
            } else if (preset_picker_open) {
                HandlePresetPicker(down, nav);
            } else if (country_picker_open) {
                HandleCountryPicker(down, nav);
            } else if (layout_picker_open) {
                HandleLayoutPicker(down, nav);
            } else if (remap_open) {
                HandleRemap(down, nav, dpad_nav);
            } else if (saves_open) {
                HandleSaves(down, nav);
            } else if (details_open) {
                const GameEntry& game = games[filtered[selected]];
                if ((down & HidNpadButton_X) && game.insertable) {
                    SetInsertedCartridge(GetInsertedCartridge() == game.path ? "" : game.path);
                }
                if ((down & HidNpadButton_Y) && game.program_id != 0) {
                    OpenSaves();
                } else if ((down & HidNpadButton_A) && game.program_id != 0) {
                    OpenPerGameSettings();
                } else if (down & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus)) {
                    details_open = false;
                    zoom_facts_stale = true; // A cartridge may have gone in or out.
                }
            } else if (PerGameOpen()) {
                HandleSettings(down, nav, dpad_nav);
            } else if (focus == Focus::Rail) {
                HandleRail(down, nav);
            } else if (tab == Tab::Library) {
                done = HandleLibrary(down, nav, result);
            } else if (tab == Tab::Install) {
                HandleInstall(down, nav);
            } else if (tab == Tab::Settings) {
                done = HandleSettings(down, nav, dpad_nav);
            } else if (tab == Tab::Paths) {
                done = HandlePaths(down, nav);
            } else {
                done = HandleArtic(down, nav, result);
            }
            if (done) {
                if (result.action != MenuAction::Launch || !NeedsShareNotice()) {
                    return result;
                }
                OpenShareNotice(result.path);
            }

            if (!install_active && !update_download_active && !update_installed &&
                !UpdateModalOpen() && !info_card && !details_open && !saves_open &&
                !layout_picker_open && !remap_open && !preset_picker_open && !country_picker_open &&
                !confirm && !PerGameOpen() && !info_sheet_open && !link_open) {
                HandleTouch();
            } else {
                shelf_touch = false; // A finger that came down before a dialog opened.
            }
            if (exit_requested) {
                Flush();
                return {MenuAction::Exit, {}};
            }
            if (pending_launch) {
                const std::string path = *pending_launch;
                pending_launch.reset();
                if (!NeedsShareNotice()) {
                    Flush();
                    return {MenuAction::Launch, path};
                }
                OpenShareNotice(path);
            }

            UpdateCompanion();
            Draw();
            Present();
            if (g_notice_frames > 0) {
                --g_notice_frames;
            }
        }
        if (remap_open) {
            CloseRemap();
        }
        Flush();
        return {MenuAction::Exit, {}};
    }

    // Releasing the framebuffer hands the nwindow back so the emulator's renderer can claim it for the launched game.
    ~Menu() {
        // Only reachable with a worker still running if appletMainLoop() bowed out mid-install.
        if (install_thread.joinable()) {
            install_thread.join();
        }
        updater_cancel = true;
        if (updater_thread.joinable()) {
            updater_thread.join();
        }
        // Not while a game runs: it would compete for the network and the SD card.
        StopCoverDownload();
        CoverShare::Stop();
        // The emulator takes the audio output from here.
        UiSound::Exit();
        if (fb_ready) {
            framebufferClose(&fb);
        }
    }

private:
    Tab tab{Tab::Library};
    Focus focus{Focus::Content};
    Tab rail_sel{Tab::Library}; // Section the drawer was entered from.

    // Options drawer.
    int drawer_cursor = 0;
    int drawer_scroll = 0;
    bool advanced_ack = false;   // The Advanced warning has been accepted this run.
    bool info_sheet_open = false;
    bool exit_requested = false;

    // Cover shelf.
    float shelf_pos = 0.0f;   // Eased towards `selected`; the difference is the slide.
    float shelf_flip = 0.0f;  // Eased towards 0 (front) or 1 (back).
    float shelf_last_time = -1.0f; // UiTime() of the last shelf frame, for the easing.
    int shelf_lap = 0; // Endless shelf: times it went round since it last settled, either way.
    bool shelf_forward = false; // The selected case is forward: A starts it, B puts it back.
    float shelf_zoom = 0.0f;    // Eased towards 0 or 1 with the above.
    float shelf_spin_yaw = 0.0f, shelf_spin_pitch = 0.0f; // Eased towards the right stick.
    HidAnalogStickState stick_right{};
    HidAnalogStickState stick_left{};
    // A case that is forward: looked at from nearer or farther (ZL / ZR), the view moved
    // with the left stick. Back to normal when the case is put back.
    float shelf_look_scale = 1.0f, shelf_look_x = 0.0f, shelf_look_y = 0.0f;
    bool shelf_back = false;
    HomeLayout home_layout{};
    // The zoom (Ui::DrawZoom): what A brings up when the forward view is the case.
    ScreenRect zoom_from{};        // Where the case stood on the shelf when it was chosen.
    int zoom_focus = 0;            // 0 Start, 1 Game Settings.
    TitleDetails zoom_details{};   // Read once, when it is chosen (a few TMD reads).
    std::vector<FactRow> zoom_facts;
    bool zoom_facts_stale = true;  // Its settings or cartridge may have changed: list again.
    ZoomLayout zoom_layout{};
    std::vector<std::shared_ptr<const CoverArt>> frame_covers; // Keeps this frame's art alive.

    // Seconds, wrapped so a float keeps its precision however long the console is on.
    static float UiTime() {
        return static_cast<float>(armTicksToNs(armGetSystemTick()) % 3'600'000'000'000ULL) /
               1e9f;
    }

    static ShelfStyle LibraryStyle() {
        return static_cast<ShelfStyle>(GetLibraryStyle());
    }

    // The library as a full-screen shelf of covers. The Grid style keeps the classic page.
    bool ShelfMode() const {
        return tab == Tab::Library && !PerGameOpen();
    }

    // GameShare left on is easy to forget, and it changes how the console behaves: say so
    // before the game starts, every time, and let it be switched off right there.
    bool share_ack = false;

    bool NeedsShareNotice() const {
        return GameShare::IsEnabled() && !share_ack;
    }

    void OpenShareNotice(const std::string& path) {
        const bool wireless =
            GameShare::GetMode() == static_cast<int>(GameShare::Mode::LocalWireless);
        ConfirmPrompt prompt;
        prompt.title = wireless ? "GameShare is on: local wireless" : "GameShare is on: Wi-Fi / LAN";
        if (wireless) {
            prompt.lines = {"This console will create its own wireless network, so",
                            "another console running Toronja Link can join directly.",
                            "While the game runs this console leaves its usual network:",
                            "FTP and anything else that needs it stop until you exit."};
        } else {
            prompt.lines = {"Another console on the same network running Toronja Link",
                            "will be able to show a screen of this game and send it",
                            "controls. This console stays on its network as usual."};
        }
        prompt.note = "B starts the game with GameShare switched off.";
        prompt.accept = "Start and share";
        prompt.cancel_label = "Start without";
        prompt.on_accept = [this, path] {
            share_ack = true;
            pending_launch = path;
        };
        prompt.on_cancel = [this, path] {
            GameShare::SetEnabled(false);
            settings_dirty = true;
            pending_launch = path;
        };
        confirm = std::move(prompt);
    }

    void GoHome() {
        SetTab(Tab::Library);
        focus = Focus::Content;
    }

    // From the library into the options screen, cursor on the drawer.
    void OpenOptions() {
        SetTab(Tab::Settings);
        EnterRail();
    }

    void ScrollDrawerIntoView() {
        const std::vector<DrawerItem> items = DrawerItems();
        const int top = DrawerItemOffset(items, drawer_cursor);
        const int visible = g_screen_h - kDrawerListTop - 8;
        const int total = DrawerItemOffset(items, static_cast<int>(items.size()));
        if (top - kDrawerHeaderH < drawer_scroll) {
            drawer_scroll = top - kDrawerHeaderH; // Keep the section title in view too.
        }
        if (top + kDrawerItemH > drawer_scroll + visible) {
            drawer_scroll = top + kDrawerItemH - visible;
        }
        drawer_scroll = std::clamp(drawer_scroll, 0, std::max(0, total - visible));
    }

    // Puts the page of drawer entry `index` on screen. With `enter` the cursor goes into the
    // page as well; without it the drawer keeps the cursor - moving through the drawer is
    // enough to change the page, as in a console's own settings.
    void ShowDrawerPage(int index, bool enter) {
        const auto& entries = DrawerEntries();
        if (index < 0 || index >= static_cast<int>(entries.size())) {
            return;
        }
        const DrawerEntry& entry = entries[index];
        switch (entry.kind) {
        case DrawerKind::Header:
            return;
        case DrawerKind::Home:
            // Leaving the options is a decision, not something the cursor does in passing.
            if (enter) {
                GoHome();
            }
            return;
        case DrawerKind::Page:
            if (tab != entry.tab) {
                SetTab(entry.tab);
            }
            break;
        case DrawerKind::Settings:
            if (entry.advanced && !advanced_ack) {
                OpenAdvancedWarning(index, enter);
                return;
            }
            if (tab != Tab::Settings) {
                SetTab(Tab::Settings);
            }
            if (settings_page != entry.category || settings_search_open) {
                SetSettingsPage(entry.category);
            }
            break;
        }
        drawer_cursor = index;
        ScrollDrawerIntoView();
        if (enter) {
            focus = Focus::Content;
        }
    }

    void ActivateDrawer(int index) {
        ShowDrawerPage(index, true);
    }

    // Shown once per run, the first time an Advanced page is opened.
    void OpenAdvancedWarning(int index, bool enter) {
        confirm = ConfirmPrompt{
            "Advanced settings",
            {"These pages are for people who know what each option does.",
             "A wrong value can make games slow, glitchy, or unable to start.",
             "Press X on any option to read what it is for before changing it."},
            "General > Reset All Settings puts everything back.",
            "Continue",
            [this, index, enter] {
                advanced_ack = true;
                ShowDrawerPage(index, enter);
            },
            // Declined: the cursor goes back to the page that is on screen.
            [this] {
                drawer_cursor = DrawerIndexFor(tab, settings_page);
                ScrollDrawerIntoView();
            },
        };
    }

    void CycleLibraryStyle(int dir) {
        const int count = static_cast<int>(ShelfStyle::Count);
        SetLibraryStyle((GetLibraryStyle() + dir + count) % count);
        settings_dirty = true;
        shelf_back = false;
        ShowNotice(std::string{"Library style: "} + ShelfStyleName(LibraryStyle()), false);
    }

    // Asks for the covers the library is missing. Quietly does nothing without internet access.
    void RequestCovers(bool manual = false, bool overwrite = false) {
        StartCoverDownload(CoverRequests(), manual, overwrite);
        if (manual) {
            cover_download_seen = IsCoverDownloadActive();
            ShowNotice(IsCoverDownloadActive() ? "Downloading covers..." : CoverDownloadDetail(),
                       false);
        }
    }

    std::vector<CoverRequest> CoverRequests() const {
        std::vector<CoverRequest> requests;
        for (const GameEntry& game : games) {
            if (!game.game_code.empty()) {
                requests.push_back({game.game_code});
            }
        }
        return requests;
    }

    bool HandleShelf(u64 down, u32 nav, MenuResult& result) {
        const int count = static_cast<int>(filtered.size());
        if (count == 0) {
            shelf_forward = false;
        }
        if (shelf_forward) {
            // A case is forward: it can be turned over and turned by hand; A starts the
            // game, B puts the case back. In the zoom, left and right choose between its
            // two buttons, Start and Game Settings, and A presses the one chosen.
            if (CaseZoom()) {
                if (nav & (DirLeft | DirUp)) {
                    zoom_focus = 0;
                }
                if (nav & (DirRight | DirDown)) {
                    zoom_focus = 1;
                }
                if ((down & HidNpadButton_Y) || ((down & HidNpadButton_A) && zoom_focus == 1)) {
                    OpenZoomSettings();
                    return false;
                }
                if ((down & HidNpadButton_Plus) && !(held & HidNpadButton_Minus)) {
                    details = zoom_details;
                    details_open = true;
                }
            }
            if (down & HidNpadButton_A) {
                shelf_forward = false;
                result = {MenuAction::Launch, games[filtered[selected]].path};
                return true;
            }
            if (down & HidNpadButton_X) {
                shelf_back = !shelf_back;
            }
            if (down & (HidNpadButton_B | HidNpadButton_Minus)) {
                shelf_forward = false;
                shelf_back = false;
            }
            return false;
        }
        if (CaseZoom() && shelf_zoom > 0.03f) {
            return false; // The case is on its way back to the shelf.
        }
        if (count > 0) {
            const int before = selected;
            if (nav & DirLeft) {
                ShelfStep(-1);
            }
            if (nav & DirRight) {
                ShelfStep(1);
            }
            if (down & HidNpadButton_ZL) {
                ShelfStep(-5);
            }
            if (down & HidNpadButton_ZR) {
                ShelfStep(5);
            }
            if (selected != before) {
                shelf_back = false;
            }
            if (down & HidNpadButton_A) {
                BringForward(); // Brought forward first; A again starts it.
            }
            if (down & HidNpadButton_X) {
                shelf_back = !shelf_back;
            }
            // Guarded so that reaching for the +/- exit combo doesn't flash the panel open.
            if ((down & HidNpadButton_Plus) && !(held & HidNpadButton_Minus)) {
                details = GetTitleDetails(games[filtered[selected]]);
                details_open = true;
            }
        }
        if (down & HidNpadButton_Y) {
            search = PromptSearch(search);
            ApplyFilter();
            shelf_back = false;
        }
        if (down & HidNpadButton_StickR) {
            OpenLink();
        }
        if (down & HidNpadButton_StickL) {
            ShowBusy("Refreshing library…");
            search.clear();
            Rescan();
        }
        if (((down & HidNpadButton_Minus) && !(held & HidNpadButton_Plus)) ||
            (down & HidNpadButton_B)) {
            OpenOptions();
        }
        return false;
    }

    // A new contact, turned onto the canvas. False while a finger stays down.
    bool PollTap(int& tx, int& ty) {
        HidTouchScreenState ts{};
        if (hidGetTouchScreenStates(&ts, 1) == 0 || ts.count == 0) {
            touch_was_down = false;
            return false;
        }
        if (touch_was_down) {
            return false;
        }
        touch_was_down = true;
        const int px = static_cast<int>(ts.touches[0].x);
        const int py = static_cast<int>(ts.touches[0].y);
        tx = px;
        ty = py;
        switch (g_rotation) {
        case 90:
            tx = py;
            ty = g_screen_h - 1 - px;
            break;
        case 180:
            tx = g_screen_w - 1 - px;
            ty = g_screen_h - 1 - py;
            break;
        case 270:
            tx = g_screen_w - 1 - py;
            ty = px;
            break;
        default:
            break;
        }
        return true;
    }

    struct TapRect {
        int x{}, y{}, w{}, h{};
        bool Contains(int px, int py) const {
            return px >= x && py >= y && px < x + w && py < y + h;
        }
    };
    TapRect confirm_accept_rect{};
    TapRect confirm_cancel_rect{};

    // The buttons a tap stands for while something is open over the page. Lists inside
    // pickers are still pad-only.
    u64 ModalTap() {
        const bool modal = info_sheet_open || info_card || confirm || details_open || link_open;
        if (!modal) {
            return 0;
        }
        int tx = 0, ty = 0;
        if (!PollTap(tx, ty)) {
            return 0;
        }
        if (info_sheet_open) {
            return HidNpadButton_B; // Anywhere closes it.
        }
        if (link_open && !confirm && !info_card) {
            for (int i = 0; i < 2; ++i) {
                if (link_option_rect[i].Contains(tx, ty)) {
                    link_sel = i;
                    PressedRect(link_option_rect[i]);
                    return HidNpadButton_A;
                }
            }
            if (link_accept_rect.Contains(tx, ty)) {
                PressedRect(link_accept_rect);
                return HidNpadButton_A;
            }
            if (link_cancel_rect.Contains(tx, ty)) {
                PressedRect(link_cancel_rect);
                return HidNpadButton_B;
            }
            return 0;
        }
        if (info_card) {
            const int last = static_cast<int>(info_card->pages.size()) - 1;
            if (tx < g_screen_w / 3) {
                return HidNpadButton_L;
            }
            return info_card->page >= last ? HidNpadButton_A : HidNpadButton_R;
        }
        if (confirm) {
            if (confirm_accept_rect.Contains(tx, ty)) {
                PressedRect(confirm_accept_rect);
                return HidNpadButton_A;
            }
            if (confirm_cancel_rect.Contains(tx, ty)) {
                PressedRect(confirm_cancel_rect);
                return HidNpadButton_B;
            }
            return 0;
        }
        return HidNpadButton_B; // The details panel.
    }

    // A finger on the shelf: where it came down and where it is (or was last).
    bool shelf_touch = false;
    int shelf_touch_x0 = 0, shelf_touch_y0 = 0, shelf_touch_x = 0, shelf_touch_y = 0;

    // The finger has been lifted from the shelf.
    void ShelfTouchUp() {
        const int dx = shelf_touch_x - shelf_touch_x0, dy = shelf_touch_y - shelf_touch_y0;
        if (std::abs(dx) < 24 && std::abs(dy) < 24) {
            HandleShelfTouch(shelf_touch_x, shelf_touch_y); // A tap.
            return;
        }
        // A slide from side to side turns the shelf after the finger: a game for each
        // 110 pixels it went, and at least one.
        const int count = static_cast<int>(filtered.size());
        if (count == 0 || shelf_forward || (CaseZoom() && shelf_zoom > 0.03f) ||
            std::abs(dx) <= std::abs(dy)) {
            return;
        }
        const int n = -dx / 110;
        ShelfStep(n != 0 ? n : (dx < 0 ? 1 : -1));
        shelf_back = false;
        UiSound::Play(UiSound::Kind::Move);
    }

    void HandleShelfTouch(int tx, int ty) {
        const HomeLayout& l = home_layout;
        const auto within = [&](int cx, int cy, int radius) {
            return (tx - cx) * (tx - cx) + (ty - cy) * (ty - cy) <= (radius + 10) * (radius + 10);
        };
        const int count = static_cast<int>(filtered.size());
        for (int i = 0; i < l.pill_count; ++i) {
            const HomePill& pill = l.pills[i];
            if (tx < pill.x || tx >= pill.x + pill.w || ty < pill.y - 6 ||
                ty >= pill.y + pill.h + 6 || count == 0) {
                continue;
            }
            Pressed(pill.x, pill.y, pill.x + pill.w, pill.y + pill.h);
            switch (pill.action) {
            case 'A':
                if (shelf_forward) {
                    shelf_forward = false;
                    pending_launch = games[filtered[selected]].path;
                } else {
                    BringForward();
                }
                break;
            case 'B':
                shelf_forward = false;
                shelf_back = false;
                break;
            case 'X':
                shelf_back = !shelf_back;
                break;
            case 'Y':
                search = PromptSearch(search);
                ApplyFilter();
                shelf_back = false;
                break;
            case 'S':
                CycleLibraryStyle(+1);
                break;
            case 'D':
                details = GetTitleDetails(games[filtered[selected]]);
                details_open = true;
                break;
            default:
                break;
            }
            return;
        }
        if (shelf_forward && CaseZoom()) {
            ZoomAt(tx, ty);
            return;
        }
        if (CaseZoom() && shelf_zoom > 0.03f) {
            return; // On its way back to the shelf.
        }
        if (shelf_forward) {
            // The case itself starts the game; anywhere else puts it back.
            const int centre = g_screen_w / 2;
            const int half = l.shelf_h * 40 / 100;
            const bool on_case = count > 0 && ty >= l.shelf_y && ty < l.shelf_y + l.shelf_h &&
                                 tx >= centre - half && tx <= centre + half;
            shelf_forward = false;
            if (on_case) {
                pending_launch = games[filtered[selected]].path;
            } else {
                shelf_back = false;
            }
            return;
        }
        const auto press_button = [&](int cx, int cy) {
            Pressed(cx - l.button_radius, cy - l.button_radius, cx + l.button_radius,
                    cy + l.button_radius);
        };
        if (within(l.link_cx, l.link_cy, l.button_radius)) {
            press_button(l.link_cx, l.link_cy);
            OpenLink();
        } else if (within(l.options_cx, l.options_cy, l.button_radius)) {
            press_button(l.options_cx, l.options_cy);
            OpenOptions();
        } else if (within(l.exit_cx, l.exit_cy, l.button_radius)) {
            press_button(l.exit_cx, l.exit_cy);
            confirm = ConfirmPrompt{"Close Toronja?", {"Returns to the Homebrew Menu."}, "",
                                    "Close", [this] { exit_requested = true; }, {}};
        } else if (count > 0 && within(l.prev_x, l.arrows_y, l.arrow_radius)) {
            ShelfStep(-1);
            shelf_back = false;
        } else if (count > 0 && within(l.next_x, l.arrows_y, l.arrow_radius)) {
            ShelfStep(1);
            shelf_back = false;
        } else if (count > 0 && ShelfCaseAt(tx, ty)) {
            // A case was under the finger: done.
        } else if (count > 0 && ty >= l.shelf_y && ty < l.shelf_y + l.shelf_h) {
            // Beside the cases: the middle brings the selected game forward; either side
            // slides the shelf.
            const int centre = g_screen_w / 2;
            const int half = l.shelf_h * 35 / 100;
            if (tx < centre - half) {
                ShelfStep(-1);
                shelf_back = false;
            } else if (tx > centre + half) {
                ShelfStep(1);
                shelf_back = false;
            } else {
                BringForward(); // A second tap starts it.
            }
        }
    }

    // A tap on the shelf: the case drawn there, nearest first (the shelf hands back where it
    // drew each). The selected one comes forward; another one is chosen. False when no case
    // was there.
    bool ShelfCaseAt(int tx, int ty) {
        const auto& cases = home_layout.cases;
        for (auto it = cases.rbegin(); it != cases.rend(); ++it) {
            if (!it->rect.Contains(static_cast<float>(tx), static_cast<float>(ty))) {
                continue;
            }
            const int steps = it->place - SelectedPlace();
            if (steps == 0) {
                BringForward(); // As A does.
            } else {
                Pressed(static_cast<int>(it->rect.x0), static_cast<int>(it->rect.y0),
                        static_cast<int>(it->rect.x1), static_cast<int>(it->rect.y1));
                ShelfStep(steps);
                shelf_back = false;
                UiSound::Play(UiSound::Kind::Move);
            }
            return true;
        }
        return false;
    }

    // The forward view is the case, in the zoom; otherwise it is the 3D banner.
    static bool CaseZoom() {
        return GetForwardView() == 0;
    }

    // A, or a tap on it: the selected game comes forward. In the zoom its case flies from
    // where the shelf drew it on the last frame.
    void BringForward() {
        if (filtered.empty()) {
            return;
        }
        PressedCase();
        shelf_forward = true;
        if (!CaseZoom()) {
            return;
        }
        shelf_back = false;
        zoom_focus = 0;
        zoom_from = {};
        const int place = SelectedPlace();
        for (auto it = home_layout.cases.rbegin(); it != home_layout.cases.rend(); ++it) {
            if (it->place == place) {
                zoom_from = it->rect;
                break;
            }
        }
        zoom_details = GetTitleDetails(games[filtered[selected]]);
        zoom_facts_stale = true;
    }

    // The zoom's Game Settings: the per-game options; leaving them comes back to the zoom.
    void OpenZoomSettings() {
        OpenPerGameSettings();
    }

    // A tap in the zoom: on its buttons, they act; on the case, it turns over; anywhere
    // else (beside them), the case goes back to the shelf.
    void ZoomAt(int tx, int ty) {
        const ZoomLayout& z = zoom_layout;
        const float x = static_cast<float>(tx), y = static_cast<float>(ty);
        for (int i = 0; i < z.pill_count; ++i) {
            const HomePill& pill = z.pills[i];
            if (tx < pill.x || tx >= pill.x + pill.w || ty < pill.y - 6 ||
                ty >= pill.y + pill.h + 6) {
                continue;
            }
            if (pill.action == 0) {
                return; // Only said: < > choose.
            }
            Pressed(pill.x, pill.y, pill.x + pill.w, pill.y + pill.h);
            if (pill.action == 'X') {
                shelf_back = !shelf_back;
            } else if (pill.action == 'B') {
                shelf_forward = false;
                shelf_back = false;
            } else {
                PressZoomButton(zoom_focus);
            }
            return;
        }
        for (int k = 0; k < 2; ++k) {
            const ScreenRect& b = z.buttons[k];
            if (b.Contains(x, y)) {
                Pressed(static_cast<int>(b.x0), static_cast<int>(b.y0), static_cast<int>(b.x1),
                        static_cast<int>(b.y1));
                zoom_focus = k;
                PressZoomButton(k);
                return;
            }
        }
        if (z.case_rect.Contains(x, y)) {
            Pressed(static_cast<int>(z.case_rect.x0), static_cast<int>(z.case_rect.y0),
                    static_cast<int>(z.case_rect.x1), static_cast<int>(z.case_rect.y1));
            shelf_back = !shelf_back;
            return;
        }
        shelf_forward = false;
        shelf_back = false;
    }

    void PressZoomButton(int button) {
        if (filtered.empty()) {
            return;
        }
        if (button == 1) {
            OpenZoomSettings();
            return;
        }
        shelf_forward = false;
        pending_launch = games[filtered[selected]].path;
    }

    // nx2-flow's "pressed" ring: what was pressed gets an accent outline that widens and
    // fades in a little over a quarter of a second, over a soft flash.
    float press_at = -10.0f;
    int press_x0 = 0, press_y0 = 0, press_x1 = 0, press_y1 = 0;

    void Pressed(int x0, int y0, int x1, int y1) {
        press_at = UiTime();
        press_x0 = x0;
        press_y0 = y0;
        press_x1 = x1;
        press_y1 = y1;
    }

    // The place on the shelf of the selected game (Ui::ShelfView::selected).
    int SelectedPlace() const {
        return selected + shelf_lap * std::max(static_cast<int>(filtered.size()), 1);
    }

    // The selected case, where the shelf drew it on the last frame; roughly there when it
    // was not drawn.
    void PressedCase() {
        const HomeLayout& l = home_layout;
        const int place = SelectedPlace();
        for (auto it = l.cases.rbegin(); it != l.cases.rend(); ++it) {
            if (it->place == place) {
                Pressed(static_cast<int>(it->rect.x0), static_cast<int>(it->rect.y0),
                        static_cast<int>(it->rect.x1), static_cast<int>(it->rect.y1));
                return;
            }
        }
        const int half_w = l.shelf_h * 35 / 100;
        const int cx = l.shelf_x + l.shelf_w / 2;
        Pressed(cx - half_w, l.shelf_y + l.shelf_h / 10, cx + half_w, l.shelf_y + l.shelf_h * 8 / 10);
    }

    void PressedRect(const TapRect& r) {
        Pressed(r.x, r.y, r.x + r.w, r.y + r.h);
    }

    void DrawPressed(Canvas& c) {
        const float t = (UiTime() - press_at) / 0.28f;
        if (t < 0.0f || t >= 1.0f) {
            return;
        }
        const int grow = static_cast<int>(3.0f + 8.0f * t), w = 4;
        const u32 color = WithAlpha(kColAccent, static_cast<u8>(230.0f * (1.0f - t)));
        const int x0 = press_x0 - grow, y0 = press_y0 - grow;
        const int x1 = press_x1 + grow, y1 = press_y1 + grow;
        const int r = std::min(18, std::min(x1 - x0, y1 - y0) / 2);
        if (t < 0.5f) {
            const u32 fill = WithAlpha(kColAccent, static_cast<u8>(70.0f * (1.0f - 2.0f * t)));
            c.FillRoundRect(press_x0, press_y0, press_x1 - press_x0, press_y1 - press_y0, r, fill);
        }
        c.FillRoundRect(x0, y0, x1 - x0, w, 2, color);
        c.FillRoundRect(x0, y1 - w, x1 - x0, w, 2, color);
        c.FillRoundRect(x0, y0 + r * 3 / 10, w, y1 - y0 - r * 6 / 10, 2, color);
        c.FillRoundRect(x1 - w, y0 + r * 3 / 10, w, y1 - y0 - r * 6 / 10, 2, color);
    }

    // The shelf goes round without end (nx2-flow's endless shelf): past the last game the
    // first comes again, either way. Not in a pile, whose games go under the floor, nor
    // when the Endless Shelf setting is off.
    bool ShelfLoops() const {
        return filtered.size() > 1 && LibraryStyle() != ShelfStyle::Pile && IsShelfEndlessOn();
    }

    // Moves the selection by `n` games; on an endless shelf it goes round, and `shelf_lap`
    // keeps the eased position going the same way instead of sliding back across them all.
    void ShelfStep(int n) {
        const int count = static_cast<int>(filtered.size());
        if (count <= 0) {
            return;
        }
        if (!ShelfLoops()) {
            selected = std::clamp(selected + n, 0, count - 1);
            return;
        }
        const int moved = selected + n;
        shelf_lap += moved >= 0 ? moved / count : -((count - 1 - moved) / count);
        selected = ((moved % count) + count) % count;
    }

    // A case for a game with no cover (after nx2-flow's App::MadeCover): coloured after its
    // icon (or its name, with no icon), the icon large, the title below and the publisher at
    // the foot. Made once per game, in a 3DS case's shape.
    const Image* MadeCover(std::size_t index) {
        if (made_covers.size() != games.size()) {
            made_covers.assign(games.size(), Image{});
        }
        Image& made = made_covers[index];
        if (!made.Empty()) {
            return &made;
        }
        const GameEntry& game = games[index];
        constexpr int H = 400;
        const int W = static_cast<int>(H * kCaseAspect);
        Canvas canvas;
        canvas.Resize(W, H);
        u32 sum[3] = {0x50, 0x58, 0x64};
        if (!game.icon.empty()) {
            u64 total[3] = {0, 0, 0};
            for (const u32 px : game.icon) {
                total[0] += px & 0xFF;
                total[1] += (px >> 8) & 0xFF;
                total[2] += (px >> 16) & 0xFF;
            }
            for (int k = 0; k < 3; ++k) {
                sum[k] = static_cast<u32>(total[k] / game.icon.size());
            }
        } else {
            u32 hash = 2166136261u;
            for (const char ch : game.title) {
                hash = (hash ^ static_cast<u8>(ch)) * 16777619u;
            }
            sum[0] = 0x40 + (hash & 0x7F);
            sum[1] = 0x40 + ((hash >> 8) & 0x7F);
            sum[2] = 0x40 + ((hash >> 16) & 0x7F);
        }
        const u32 base = MakeColor(static_cast<u8>(sum[0]), static_cast<u8>(sum[1]),
                                   static_cast<u8>(sum[2]));
        FillGradientV(canvas, 0, 0, W, H, MixColor(base, MakeColor(0, 0, 0), 0.30f),
                      MixColor(base, MakeColor(0, 0, 0), 0.78f));
        constexpr int side = 176, top = 34;
        if (!game.icon.empty() && game.icon_size > 0) {
            canvas.BlitIcon(game.icon, game.icon_size, (W - side) / 2, top, side);
        } else {
            FillDisc(canvas, W / 2.0f, top + side / 2.0f, side * 0.42f,
                     MixColor(base, MakeColor(255, 255, 255), 0.18f));
            const std::string initial = game.title.substr(0, game.title.empty() ? 0 : 1);
            g_font.Draw(canvas, (W - g_font.Measure(initial, 96)) / 2, top + side / 2 + 34,
                        initial, 96, MakeColor(255, 255, 255));
        }
        std::vector<std::string> lines = WrapLines(g_font, game.title, 26, W - 40);
        if (lines.size() > 2) {
            lines.resize(2);
            lines.back() = g_font.Truncate(lines.back() + " ...", 26, W - 40);
        }
        int y = top + side + 46;
        for (const std::string& line : lines) {
            g_font.Draw(canvas, (W - g_font.Measure(line, 26)) / 2, y, line, 26,
                        MakeColor(255, 255, 255));
            y += 32;
        }
        const std::string publisher = g_font.Truncate(game.publisher, 16, W - 40);
        g_font.Draw(canvas, (W - g_font.Measure(publisher, 16)) / 2, H - 20, publisher, 16,
                    WithAlpha(MakeColor(255, 255, 255), 0xB0));
        made.w = W;
        made.h = H;
        made.px.assign(canvas.Data(), canvas.Data() + static_cast<std::size_t>(W) * H);
        return &made;
    }

    void DrawShelfHome(Canvas& c) {
        const int count = static_cast<int>(filtered.size());
        // The easing goes by the time since the last frame (nx2-flow's way), so the shelf
        // moves at the same speed whatever the frame rate: each rate below is the share of
        // the way covered in one 60 Hz frame.
        const float now = UiTime();
        float dt = shelf_last_time < 0.0f ? 1.0f / 60.0f : now - shelf_last_time;
        shelf_last_time = now;
        dt = std::clamp(dt, 0.0f, 0.1f);
        const auto ease = [dt](float rate) {
            return 1.0f - std::pow(1.0f - rate, dt * 60.0f);
        };
        // Ease towards the selection: this is all the sliding and turning there is. On an
        // endless shelf the position runs on past the games' own places (shelf_lap); once
        // it is no longer endless it comes back to them at once.
        const bool loops = ShelfLoops();
        if (!loops && shelf_lap != 0) {
            shelf_lap = 0;
            shelf_pos = static_cast<float>(selected);
        }
        const float target = static_cast<float>(selected + shelf_lap * std::max(count, 1));
        shelf_pos += (target - shelf_pos) * ease(0.26f);
        if (std::abs(target - shelf_pos) < 0.003f) {
            shelf_pos = target;
        }
        if (!loops) {
            shelf_pos = std::clamp(shelf_pos, 0.0f, static_cast<float>(std::max(0, count - 1)));
        } else if (shelf_pos == target && shelf_lap != 0) {
            // Settled: back to the games' own places, where nothing moves.
            shelf_lap = 0;
            shelf_pos = static_cast<float>(selected);
        }
        const float flip_target = shelf_back ? 1.0f : 0.0f;
        shelf_flip += (flip_target - shelf_flip) * ease(0.20f);
        if (std::abs(flip_target - shelf_flip) < 0.004f) {
            shelf_flip = flip_target;
        }
        const float zoom_target = shelf_forward && count > 0 ? 1.0f : 0.0f;
        shelf_zoom += (zoom_target - shelf_zoom) * ease(0.20f);
        if (std::abs(zoom_target - shelf_zoom) < 0.004f) {
            shelf_zoom = zoom_target;
        }
        // The right stick turns the selected case like a model in a viewer; let go and
        // it comes back.
        const auto axis = [](s32 value) {
            const float f = static_cast<float>(value) / 32767.0f;
            return std::abs(f) < 0.14f ? 0.0f : std::clamp(f, -1.0f, 1.0f);
        };
        if (shelf_forward && count > 0 && !CaseZoom()) {
            // Held, not tapped: the view glides.
            if (held & HidNpadButton_ZR) {
                shelf_look_scale = std::min(2.6f, shelf_look_scale * std::pow(1.022f, dt * 60.0f));
            }
            if (held & HidNpadButton_ZL) {
                shelf_look_scale = std::max(0.55f, shelf_look_scale / std::pow(1.022f, dt * 60.0f));
            }
            // The view moves the way the stick is pushed, so the case goes the other way.
            const float reach_x = g_screen_w * 0.55f, reach_y = g_screen_h * 0.45f;
            shelf_look_x = std::clamp(shelf_look_x - axis(stick_left.x) * 540.0f * dt, -reach_x, reach_x);
            shelf_look_y = std::clamp(shelf_look_y + axis(stick_left.y) * 540.0f * dt, -reach_y, reach_y);
        } else if (shelf_zoom <= 0.0f) {
            shelf_look_scale = 1.0f;
            shelf_look_x = shelf_look_y = 0.0f;
        }
        const float yaw_target = -axis(stick_right.x) * 2.7f;
        const float pitch_target = axis(stick_right.y) * 0.95f;
        shelf_spin_yaw += (yaw_target - shelf_spin_yaw) * ease(0.22f);
        shelf_spin_pitch += (pitch_target - shelf_spin_pitch) * ease(0.22f);
        if (std::abs(shelf_spin_yaw) < 0.002f && yaw_target == 0.0f) {
            shelf_spin_yaw = 0.0f;
        }
        if (std::abs(shelf_spin_pitch) < 0.002f && pitch_target == 0.0f) {
            shelf_spin_pitch = 0.0f;
        }

        // No waiting screen (nx2-flow's way): a game whose cover isn't in memory yet wears a
        // case made from its icon and its name (MadeCover) until the cover arrives, two a frame.
        covers_loading = false;

        frame_covers.clear();
        int budget = 2; // At most two covers decoded per frame.
        const auto get = [&](int i) {
            const GameEntry& game = games[filtered[i]];
            ShelfItem item;
            auto art = IsCoversShown() ? GetCover(game.game_code, game.program_id, budget)
                                       : nullptr;
            if (art) {
                item.cover = &art->image;
                item.full_wrap = art->full_wrap;
                frame_covers.push_back(std::move(art));
            } else if (IsCoversShown()) {
                item.cover = MadeCover(static_cast<std::size_t>(filtered[i]));
            }
            item.icon = &game.icon;
            item.icon_size = game.icon_size;
            {
                const std::size_t index = static_cast<std::size_t>(filtered[i]);
                if (icon_images.size() != games.size()) {
                    icon_images.assign(games.size(), Image{});
                }
                Image& image = icon_images[index];
                if (image.Empty() && !game.icon.empty() && game.icon_size > 0) {
                    image.w = image.h = game.icon_size;
                    image.px = game.icon;
                }
                item.icon_image = &image;
            }
            item.title = game.title;
            item.publisher = game.publisher;
            item.badge = game.file_type;
            if (i == selected) {
                if (game.program_id != 0) {
                    item.back_text.push_back("Title ID  " + FormatTitleId(game.program_id));
                }
                if (!game.game_code.empty()) {
                    item.back_text.push_back("Game code  " + game.game_code);
                }
                if (!game.file_type.empty()) {
                    item.back_text.push_back("Format  " + game.file_type);
                }
                item.back_text.push_back(game.installed ? "Installed on the emulated SD card"
                                                        : "Runs from the games folder");
                if (game.encrypted) {
                    item.back_text.push_back("Encrypted: needs the console's keys");
                }
            }
            return item;
        };

        HomeView view;
        view.screen_w = g_screen_w;
        view.screen_h = g_screen_h;
        view.style = LibraryStyle();
        view.position = shelf_pos;
        // The selected game turns over and comes forward, not whichever the sliding shelf
        // has nearest the middle.
        view.selected = SelectedPlace();
        view.count = count;
        view.loop = ShelfLoops();
        view.flip = shelf_flip;
        const Banner::Model* banner =
            count > 0 && GetForwardView() == 1 && (shelf_forward || shelf_zoom > 0.0f)
                ? BannerFor(games[filtered[selected]])
                : nullptr;
        UpdateJingle(count > 0 && shelf_forward ? &games[filtered[selected]] : nullptr);
        // The zoom draws the case itself, over the shelf: the shelf leaves it out meanwhile.
        const bool zoomed = CaseZoom() && count > 0 && shelf_zoom > 0.001f;
        view.zoom = banner != nullptr || CaseZoom() ? 0.0f : shelf_zoom;
        view.hide_selected = zoomed;
        view.spin_yaw = shelf_spin_yaw;
        view.spin_pitch = shelf_spin_pitch;
        view.forward = shelf_forward;
        view.link_state = GameShare::LinkState();
        view.look_scale = shelf_look_scale;
        view.look_x = shelf_look_x;
        view.look_y = shelf_look_y;
        view.time = UiTime();
        view.app_name = "Toronja";
#if defined(__SWITCH2__)
        view.app_tag = "for Switch 2";
#endif
        std::string counter;
        if (count > 0) {
            const GameEntry& game = games[filtered[selected]];
            view.title = game.title;
            view.publisher = game.publisher;
            counter = std::to_string(selected + 1) + " of " + std::to_string(count);
        }
        // The end of a download is said out loud, whatever came of it.
        const bool downloading = IsCoverDownloadActive();
        if (cover_download_seen && !downloading) {
            const std::string detail = CoverDownloadDetail();
            if (!detail.empty()) {
                ShowNotice(detail, CoverDownloadStatus() == "No connection");
            }
        }
        cover_download_seen = downloading;
        if (downloading) {
            counter += (counter.empty() ? "" : "   ") + std::string{"Covers "} +
                       std::to_string(CoverDownloadDone()) + "/" +
                       std::to_string(CoverDownloadTotal());
        }
        view.counter = counter;
        view.search = search;
        view.compact = g_screen_w < 1000;
        view.show_arrows = IsShelfArrowsShown();
        view.show_title = IsShelfTitleShown();
        view.bar_style = zoomed ? 2 : GetShelfBarStyle(); // The zoom has a bar of its own.
        if (count > 0 && IsShelfCoverBackdropOn()) {
            // The selected game's cover behind the shelf (its icon when covers are off, or
            // the case made for it until the cover is loaded). Kept alive by frame_covers.
            const ShelfItem chosen = get(selected);
            if (chosen.cover != nullptr && !chosen.cover->Empty()) {
                view.backdrop = chosen.cover;
                view.backdrop_wrap = chosen.full_wrap;
            } else if (chosen.icon_image != nullptr && !chosen.icon_image->Empty()) {
                view.backdrop = chosen.icon_image;
            }
        }
        home_layout = DrawHome(c, g_font, view, get);
        zoom_layout = {};
        if (zoomed) {
            const GameEntry& game = games[filtered[selected]];
            if (zoom_facts_stale) {
                zoom_facts = TitleFacts(game, zoom_details, true);
                zoom_facts_stale = false;
            }
            ZoomView zoom;
            zoom.screen_w = g_screen_w;
            zoom.screen_h = g_screen_h;
            zoom.zoom = shelf_zoom;
            zoom.flip = shelf_flip;
            zoom.time = view.time;
            zoom.spin_yaw = shelf_spin_yaw;
            zoom.spin_pitch = shelf_spin_pitch;
            zoom.from = zoom_from;
            zoom.title = game.title;
            zoom.publisher = game.publisher;
            zoom.facts = zoom_facts;
            zoom.focus = zoom_focus;
            zoom.active = shelf_forward;
            zoom.bar_style = GetShelfBarStyle();
            zoom_layout = DrawZoom(c, g_font, zoom, get(selected));
        }
        if (banner != nullptr && shelf_zoom > 0.02f) {
            DrawBannerPanel(c, *banner, shelf_zoom);
        }

        if (count == 0) {
            const char* line1 = search.empty() ? "No games found" : "No game matches the search";
            const std::string line2 =
                search.empty() ? "Copy your games to " + paths.roms_dir : "Press Y to search again";
            const std::string shown = g_font.TruncateFront(line2, 18, g_screen_w - 96);
            const int mid = home_layout.shelf_y + home_layout.shelf_h / 2;
            g_font.Draw(c, (g_screen_w - g_font.Measure(line1, 28)) / 2, mid - 8, line1, 28,
                        kColText);
            g_font.Draw(c, (g_screen_w - g_font.Measure(shown, 18)) / 2, mid + 26, shown, 18,
                        kColTextDim);
            const char* line3 = "- opens the options, where the games folder can be changed";
            g_font.Draw(c, (g_screen_w - g_font.Measure(line3, 16)) / 2, mid + 54, line3, 16,
                        kColTextDim);
        }
    }

    void DrawDrawerPanel(Canvas& c, bool focused) {
        const std::vector<DrawerItem> items = DrawerItems();
        const std::string version = std::string{"Version "} + CurrentVersion();
        DrawDrawer(c, g_font, 0, 0, g_screen_h, "Toronja", version, items,
                   DrawerIndexFor(tab, settings_page), drawer_cursor, focused, drawer_scroll,
                   UiTime());
    }

    // The sheet X brings up: what the focused option is for.
    void DrawSettingInfo(Canvas& c) {
        const int sel = SettingsSel();
        if (sel < 0 || sel >= static_cast<int>(settings_rows.size())) {
            info_sheet_open = false;
            return;
        }
        const SettingsRow& row = settings_rows[sel];
        std::vector<std::string> facts;
        if (row.value) {
            facts.push_back("Now: " + row.value());
        }
        if (row.needs_restart) {
            facts.push_back("Takes effect the next time a game starts.");
        }
        if (!PerGameOpen() && IsAdvancedCategory(settings_page)) {
            facts.push_back("Advanced option: leave it alone unless you know you need it.");
        }
        DrawInfoSheet(c, g_font, g_screen_w, g_screen_h, kContentX, row.label,
                      row.description.empty() ? "No description for this option yet."
                                              : row.description,
                      facts, "A / B / X  Close");
    }
    std::vector<GameEntry> games;
    // Each game's icon as an Image, made the first time the shelf shows it (`games`'s order).
    std::vector<Image> icon_images;
    // A case made for each game with no cover yet (MadeCover), same order.
    std::vector<Image> made_covers;
    std::vector<int> filtered; // Indices into `games` after search filtering.
    int selected = 0;          // Index into `filtered`.
    int scroll_row = 0;
    int paths_sel = 0;
    int artic_sel = 0;
    std::string search;
    SwitchPaths paths{};
    SystemFileSetupState artic_install_state{};
    bool artic_state_loaded = false;

    // Settings tab.
    Category settings_page{Category::General};
    bool cover_download_seen{}; // A cover download was running the last time we looked.
    int cover_share_serial{};   // The last cover transfer news that was shown.
    bool settings_adjusting{};  // A number has been taken hold of: left and right change it.
    bool covers_loading{};      // The library waits for its first covers behind a bar.
    float covers_loading_since{};
    bool usb_volume_seen{};     // A USB drive has been mounted during this run.
    std::vector<SettingsRow> settings_rows;
    // Kept per page so switching back lands where the cursor was left.
    std::array<int, NumCategories> settings_sel{};
    std::array<int, NumCategories> settings_scroll{};
    bool settings_search_open = false;
    std::string settings_search_query;
    int settings_search_sel = 0;
    int settings_search_scroll = 0;

    std::uint64_t per_game_id = 0;
    std::string per_game_title;
    bool per_game_dirty = false;
    Category per_game_return_page{Category::General};
    std::array<int, NumCategories> per_game_sel{};
    std::array<int, NumCategories> per_game_scroll{};

    Repeater repeater;      // The left stick.
    Repeater dpad_repeater; // The d-pad.
    Framebuffer fb{};
    PadState* pad_state = nullptr;
    u64 held = 0; // This frame's held buttons.
    bool fb_ready = false;
    bool settings_dirty = false; // Edited settings not yet written to config.ini.
    bool paths_dirty = false;
    // Whether the second ROM folder's device is attached. Sampled rather than stat'd per frame.
    bool roms_dir_2_present = false;

    // Library detail panel.
    bool details_open = false;
    TitleDetails details{};

    // Save manager.
    bool saves_open = false;
    SaveKind saves_kind{SaveKind::SaveData};
    std::uint64_t saves_extdata_id = 0;
    std::vector<SaveBackup> saves_backups;
    bool saves_present = false; // Whether the emulated card holds a save of the current kind.
    int saves_sel = 0;
    int saves_scroll = 0;

    // R3 screen-layout picker.
    bool layout_picker_open = false;
    int layout_picker_sel = 0;

    // Preset picker the reset row opens.
    bool preset_picker_open = false;
    int preset_sel = 0;

    bool country_picker_open = false;
    int country_sel = 0;
    int country_scroll = 0;

    // Controller remapping page.
    bool remap_open = false;
    int remap_sel = 0;
    int remap_scroll = 0;

    // Confirmation for the settings rows that destroy something.
    struct ConfirmPrompt {
        std::string title;
        std::vector<std::string> lines;
        std::string note;
        const char* accept;
        std::function<void()> on_accept;
        std::function<void()> on_cancel;
        const char* cancel_label{}; // "Cancel" unless B does something else here.
    };
    std::optional<ConfirmPrompt> confirm;

    // Install page.
    std::string install_dir;
    std::vector<DirEntry> install_dirs;
    std::vector<CiaEntry> install_cias;
    int install_sel = 0;
    int install_scroll = 0;
    bool install_listed = false; // Whether install_dir has been read at least once.

    // The installation worker.
    std::thread install_thread;
    std::atomic<bool> install_done{false};
    std::atomic<std::size_t> install_written{0};
    std::atomic<std::size_t> install_total{0};
    InstallResult install_result{};
    std::string install_name;
    bool install_active = false;

    // GitHub update checker/downloader. Only one updater worker is active at a time.
    std::thread updater_thread;
    std::atomic<bool> updater_done{false};
    // The silent startup check does not block launching a game, so the menu can be torn down with
    // it still in flight. Without this the join below would wait out the GitHub request timeouts.
    std::atomic<bool> updater_cancel{false};
    bool update_check_active = false;
    UpdateCheckKind update_check_kind = UpdateCheckKind::Silent;
    bool update_download_active = false;
    bool update_installed = false;
    std::atomic<std::uint64_t> update_downloaded{0};
    std::atomic<std::uint64_t> update_total{0};
    UpdateCheckResult update_check_result{};
    UpdateInstallResult update_install_result{};
    UpdateRelease update_release{};

    std::optional<InfoCard> info_card;
    std::string update_from_version;
    // Set when the What's New card went up without cached notes, so the startup check can fill
    // them in behind it.
    bool info_card_notes_pending = false;

    void Rescan() {
        games = ScanGames();
        icon_images.clear();
        made_covers.clear();
        paths = GetPaths();
        RefreshRomsDir2Presence();
        // Only seeds the Install page's starting folder: once it has been browsed, an empty
        // install_dir means the device list and must be left alone.
        if (!install_listed && install_dir.empty()) {
            install_dir = paths.roms_dir;
        }
        ApplyFilter();
        // The library opens on the game that was started last, here and after coming
        // back from it, instead of on the first one. A game that is no longer there
        // leaves the selection where ApplyFilter put it.
        if (const std::string& last = GetLastGame(); !last.empty()) {
            for (int i = 0; i < static_cast<int>(filtered.size()); ++i) {
                if (games[filtered[i]].path == last) {
                    selected = i;
                    shelf_pos = static_cast<float>(i);
                    shelf_lap = 0;
                    break;
                }
            }
        }
        EnsureCoverFolders();
        ResetCoverCache();
        RequestCovers();
        covers_loading = true;
        covers_loading_since = UiTime();
    }

    // A drive appearing or leaving changes what the second ROM folder holds, and the library has
    // to follow it. Path edits in progress are left alone, since Rescan() would drop them.
    void HandleUsbStorageChange() {
        const bool was_present = roms_dir_2_present;
        RefreshRomsDir2Presence();

        const std::vector<UsbVolume> volumes = GetUsbVolumes();
        if (volumes.empty()) {
            // Only worth saying when a drive was in use: one was mounted earlier and a
            // games folder on it is set up (Folders). The first check after start-up
            // reports "no drive" too, which is not news.
            if (usb_volume_seen && !paths.roms_dir_2.empty()) {
                ShowNotice("USB storage disconnected", false);
            }
            usb_volume_seen = false;
        } else if (volumes.size() == 1) {
            usb_volume_seen = true;
            ShowNotice(volumes.front().label + " mounted as " + volumes.front().root, false);
        } else {
            usb_volume_seen = true;
            ShowNotice(std::to_string(volumes.size()) + " USB volumes mounted", false);
        }

        if (roms_dir_2_present != was_present && !paths.roms_dir_2.empty() && !paths_dirty) {
            ShowBusy("Refreshing library...");
            Rescan();
        }
    }

    // The PC turned on or off, or another address: a second ROM folder on "pc:" holds other
    // games now (or none). Path edits in progress are left alone, as for a USB drive.
    void HandlePcStorageChange() {
        RefreshRomsDir2Presence();
        if (paths.roms_dir_2.starts_with("pc:") && !paths_dirty) {
            ShowBusy("Refreshing library...");
            Rescan();
        }
    }

    // Switch tabs persisting any pending edits when leaving an editing page so a disk write
    // happens once per editing session rather than once per adjustment.
    void SetTab(Tab next) {
        if (tab == Tab::Settings && next != Tab::Settings) {
            FlushSettings();
        }
        if (tab == Tab::Paths && next != Tab::Paths) {
            // The library on screen came from the old directory so it must be re-read.
            const bool stale = ScanInputsChanged();
            FlushPaths();
            if (stale) {
                ShowBusy("Refreshing library...");
                search.clear();
                Rescan();
            }
        }
        tab = next;
        if (tab == Tab::Paths) {
            RefreshRomsDir2Presence();
        }
        if (tab == Tab::Install && !install_listed) {
            ShowBusy("Reading CIAs...");
            RefreshInstallList();
        }
        if (tab == Tab::Settings) {
            RefreshShaderCacheSize();
            SetSettingsPage(settings_page);
        }
        if (tab == Tab::Artic && !artic_state_loaded) {
            ShowBusy("Checking system files...");
            artic_install_state = GetSystemFileSetupState();
            artic_state_loaded = true;
        }
    }

    bool PerGameOpen() const {
        return per_game_id != 0;
    }

    static Category FirstOverridablePage() {
        for (int i = 0; i < NumCategories; ++i) {
            const auto page = static_cast<Category>(i);
            if (CategoryHasOverridables(page)) {
                return page;
            }
        }
        return Category::General;
    }

    void SetSettingsPage(Category page) {
        settings_search_open = false;
        RefreshUniqueDataStatus();
        settings_page = page;
        settings_rows = PerGameOpen() ? BuildGameCategoryRows(page) : BuildCategoryRows(page);
        SettingsSel() = SettleSettingsSelection(SettingsSel(), +1);
        ScrollSettingsIntoView();
    }

    void OpenSettingsSearch() {
        const auto text = PromptSettingText("Search settings", "Name of a setting",
                                            settings_search_query, 40);
        if (!text) {
            return;
        }
        settings_search_query = *text;
        settings_rows = PerGameOpen() ? BuildGameSearchRows(settings_search_query)
                                      : BuildSearchRows(settings_search_query);
        settings_search_open = true;
        settings_search_sel = 0;
        settings_search_scroll = 0;
        if (settings_rows.empty()) {
            ShowNotice("No setting matches \"" + settings_search_query + "\"", true);
            CloseSettingsSearch();
        }
    }

    void CloseSettingsSearch() {
        SetSettingsPage(settings_page);
    }

    int& SettingsSel() {
        if (settings_search_open) {
            return settings_search_sel;
        }
        auto& cursors = PerGameOpen() ? per_game_sel : settings_sel;
        return cursors[static_cast<std::size_t>(settings_page)];
    }

    int& SettingsScroll() {
        if (settings_search_open) {
            return settings_search_scroll;
        }
        auto& scrolls = PerGameOpen() ? per_game_scroll : settings_scroll;
        return scrolls[static_cast<std::size_t>(settings_page)];
    }

    int SettleSettingsSelection(int index, int dir) const {
        const int count = static_cast<int>(settings_rows.size());
        if (count == 0) {
            return 0;
        }
        index = std::clamp(index, 0, count - 1);
        for (int i = index; i >= 0 && i < count; i += dir) {
            if (!settings_rows[i].is_header) {
                return i;
            }
        }
        for (int i = index; i >= 0 && i < count; i -= dir) {
            if (!settings_rows[i].is_header) {
                return i;
            }
        }
        return index;
    }

    // True while the edited scan inputs differ from what the last scan used.
    bool ScanInputsChanged() const {
        const SwitchPaths& live = GetPaths();
        return paths.roms_dir != live.roms_dir || paths.roms_dir_2 != live.roms_dir_2 ||
               paths.scan_recursive != live.scan_recursive;
    }

    // The user directory only moves on the next launch.
    bool RestartPending() const {
        return paths.user_dir != GetActiveUserDir();
    }

    void Flush() {
        if (PerGameOpen()) {
            ClosePerGameSettings();
        }
        FlushSettings();
        FlushPaths();
    }

    void FlushSettings() {
        if (settings_dirty) {
            CommitSettings();
            settings_dirty = false;
        }
    }

    void FlushPaths() {
        if (paths_dirty) {
            SetPaths(paths);
            paths_dirty = false;
        }
    }

    void ApplyFilter() {
        filtered.clear();
        const std::string needle = ToLowerAscii(search);
        for (int i = 0; i < static_cast<int>(games.size()); ++i) {
            if (needle.empty() || ToLowerAscii(games[i].title).find(needle) != std::string::npos) {
                filtered.push_back(i);
            }
        }
        selected = std::clamp(selected, 0, std::max(0, static_cast<int>(filtered.size()) - 1));
        scroll_row = 0;
        shelf_pos = static_cast<float>(selected);
        shelf_lap = 0;
    }

    // Returns true if the menu should return `result` to the caller.
    bool HandleLibrary(u64 down, u32 nav, MenuResult& result) {
        if (down & HidNpadButton_L) {
            CycleLibraryStyle(-1);
        }
        if (down & HidNpadButton_R) {
            CycleLibraryStyle(+1);
        }
        if (ShelfMode()) {
            return HandleShelf(down, nav, result);
        }
        const Grid grid = ComputeGrid();
        const int count = static_cast<int>(filtered.size());
        if (count > 0) {
            if (nav & DirLeft) {
                selected = std::max(0, selected - 1);
            }
            if (nav & DirRight) {
                selected = std::min(count - 1, selected + 1);
            }
            if (nav & DirUp) {
                selected = std::max(0, selected - grid.cols);
            }
            if (nav & DirDown) {
                selected = std::min(count - 1, selected + grid.cols);
            }
            if (down & HidNpadButton_A) {
                result = {MenuAction::Launch, games[filtered[selected]].path};
                return true;
            }
            // Guarded so that reaching for the +/- exit combo doesn't flash the panel open.
            if ((down & HidNpadButton_Plus) && !(held & HidNpadButton_Minus)) {
                details = GetTitleDetails(games[filtered[selected]]);
                details_open = true;
            }
        }
        if (down & HidNpadButton_X) {
            search = PromptSearch(search);
            ApplyFilter();
        }
        if (down & HidNpadButton_Y) {
            // Rescanning the SD card blocks
            ShowBusy("Refreshing library…");
            search.clear();
            Rescan();
        }
        if (down & HidNpadButton_B) {
            EnterRail();
        }
        EnsureVisible(grid);
        return false;
    }

    void OpenSaves() {
        ShowBusy("Reading saves...");
        saves_extdata_id = GetExtDataId(games[filtered[selected]]);
        saves_kind = SaveKind::SaveData;
        saves_sel = 0;
        saves_scroll = 0;
        RefreshSaves();
        details_open = false;
        saves_open = true;
    }

    void RefreshSaves() {
        const GameEntry& game = games[filtered[selected]];
        saves_backups = ListBackups(game, saves_kind, saves_extdata_id);
        saves_present = HasSaveData(game, saves_kind, saves_extdata_id);
        saves_sel =
            std::clamp(saves_sel, 0, std::max(0, static_cast<int>(saves_backups.size()) - 1));
    }

    void HandleSaves(u64 down, u32 nav) {
        const int count = static_cast<int>(saves_backups.size());
        if (nav & DirUp) {
            saves_sel = std::max(0, saves_sel - 1);
        }
        if (nav & DirDown) {
            saves_sel = std::min(std::max(0, count - 1), saves_sel + 1);
        }
        // A title without extdata has nothing to switch to.
        if ((nav & (DirLeft | DirRight)) && saves_extdata_id != 0) {
            saves_kind =
                saves_kind == SaveKind::SaveData ? SaveKind::ExtData : SaveKind::SaveData;
            saves_sel = 0;
            saves_scroll = 0;
            RefreshSaves();
        }
        saves_scroll = std::clamp(saves_scroll, std::max(0, saves_sel - kSavesRows + 1),
                                  std::max(0, std::min(saves_sel, count - kSavesRows)));
        if (down & HidNpadButton_X) {
            PromptBackup();
        }
        if ((down & HidNpadButton_A) && saves_sel < count) {
            OpenRestoreConfirm(saves_backups[saves_sel]);
        }
        if ((down & HidNpadButton_Y) && saves_sel < count) {
            OpenDeleteBackupConfirm(saves_backups[saves_sel]);
        }
        if (down & HidNpadButton_B) {
            saves_open = false;
            details_open = true;
        }
    }

    void PromptBackup() {
        const std::optional<std::string> entered =
            PromptSettingText("Backup name", "Name for this backup", DefaultBackupName(), 64);
        if (!entered) {
            return;
        }
        const std::string name = SanitizeBackupName(*entered);
        if (name.empty()) {
            ShowNotice("That name can't be used", true);
            return;
        }
        const bool exists = std::any_of(saves_backups.begin(), saves_backups.end(),
                                        [&name](const SaveBackup& b) { return b.name == name; });
        if (exists) {
            confirm = ConfirmPrompt{"Overwrite backup",
                                    {"\"" + name + "\" already exists.", "It will be replaced."},
                                    {},
                                    "Overwrite",
                                    [this, name] { RunExport(name); },
                                    {}};
            return;
        }
        RunExport(name);
    }

    void RunExport(const std::string& name) {
        ShowBusy("Backing up...");
        const SaveResult result =
            ExportSave(games[filtered[selected]], saves_kind, saves_extdata_id, name);
        if (result == SaveResult::Success) {
            saves_sel = 0;
            saves_scroll = 0;
            RefreshSaves();
            ShowNotice("Backed up as " + name, false);
        } else {
            ShowNotice(SaveResultText(result), true);
        }
    }

    void OpenRestoreConfirm(const SaveBackup& backup) {
        confirm = ConfirmPrompt{
            "Restore backup",
            {std::string{SaveKindName(saves_kind)} + " will be replaced with",
             "\"" + backup.name + "\"."},
            "The save currently on the card is deleted.",
            "Restore",
            [this, backup] { RunRestore(backup); },
            {}};
    }

    void RunRestore(const SaveBackup& backup) {
        ShowBusy("Restoring...");
        const SaveResult result =
            ImportSave(games[filtered[selected]], saves_kind, saves_extdata_id, backup);
        RefreshSaves();
        ShowNotice(result == SaveResult::Success ? "Restored " + backup.name
                                                 : std::string{SaveResultText(result)},
                   result != SaveResult::Success);
    }

    void OpenDeleteBackupConfirm(const SaveBackup& backup) {
        confirm = ConfirmPrompt{"Delete backup",
                                {"\"" + backup.name + "\" will be deleted."},
                                {},
                                "Delete",
                                [this, backup] { RunDeleteBackup(backup); },
                                {}};
    }

    void RunDeleteBackup(const SaveBackup& backup) {
        ShowBusy("Deleting...");
        const bool ok = DeleteBackup(backup);
        RefreshSaves();
        ShowNotice(ok ? "Deleted " + backup.name : std::string{"Could not delete that backup"},
                   !ok);
    }

    // Row model for the Install page: ".." (unless listing devices), then subfolders, then CIAs.
    int InstallParentRows() const {
        return install_dir.empty() ? 0 : 1;
    }

    int InstallRowCount() const {
        return InstallParentRows() + static_cast<int>(install_dirs.size()) +
               static_cast<int>(install_cias.size());
    }

    // The CIA under the cursor, or nothing when it sits on ".." or a folder.
    const CiaEntry* SelectedCia() const {
        const int i = install_sel - InstallParentRows() - static_cast<int>(install_dirs.size());
        if (i < 0 || i >= static_cast<int>(install_cias.size())) {
            return nullptr;
        }
        return &install_cias[i];
    }

    void RefreshInstallList() {
        // Stepping up out of a device root lands on the device list, which holds no files.
        install_dirs = install_dir.empty() ? ListDevices() : ListSubdirectories(install_dir);
        install_cias = install_dir.empty() ? std::vector<CiaEntry>{} : ListCiaFiles(install_dir);
        install_sel = std::clamp(install_sel, 0, std::max(0, InstallRowCount() - 1));
        install_listed = true;
    }

    void EnterInstallDir(const std::string& next) {
        install_dir = next;
        install_sel = 0;
        install_scroll = 0;
        RefreshInstallList();
    }

    void HandleInstall(u64 down, u32 nav) {
        const int count = InstallRowCount();
        install_sel = std::clamp(install_sel, 0, std::max(0, count - 1));
        if (nav & DirUp) {
            install_sel = std::max(0, install_sel - 1);
        }
        if (nav & DirDown) {
            install_sel = std::min(std::max(0, count - 1), install_sel + 1);
        }
        install_scroll = std::clamp(install_scroll, std::max(0, install_sel - InstallRows() + 1),
                                    std::max(0, std::min(install_sel, count - InstallRows())));
        if (down & HidNpadButton_A) {
            const int base = InstallParentRows();
            const int di = install_sel - base;
            if (base == 1 && install_sel == 0) {
                EnterInstallDir(ParentDirectory(install_dir));
            } else if (di < static_cast<int>(install_dirs.size())) {
                EnterInstallDir(install_dirs[di].path);
            } else if (const CiaEntry* cia = SelectedCia()) {
                TryStartInstall(*cia);
            }
        }
        if (down & HidNpadButton_Y) {
            ShowBusy("Reading CIAs...");
            RefreshInstallList();
        }
        if (down & HidNpadButton_B) {
            EnterRail();
        }
    }

    void TryStartInstall(const CiaEntry& cia) {
        if (!cia.readable) {
            ShowNotice(cia.name + ": not a valid CIA", true);
            return;
        }
        if (ConfirmInstall(cia)) {
            StartInstall(cia);
        }
    }

    void StartInstall(const CiaEntry& cia) {
        install_name = cia.name;
        install_written = 0;
        install_total = cia.size;
        install_done = false;
        install_active = true;
        install_thread = std::thread([this, path = cia.path] {
            const Common::Horizon::CpuBoostScope boost;
            install_result = InstallCia(path, [this](std::size_t written, std::size_t total) {
                install_written = written;
                install_total = total;
            });
            install_done = true;
        });
    }

    void PumpInstall() {
        if (!install_done) {
            return;
        }
        install_thread.join();
        install_active = false;
        const bool ok = install_result == InstallResult::Success;
        ShowNotice(install_name + ": " + InstallResultText(install_result), !ok);
        RefreshInstallList();
        if (ok) {
            // A successful install may have put a new title in the library's reach.
            games = ScanGames();
        icon_images.clear();
        made_covers.clear();
            ApplyFilter();
        }
    }

    // Blocks on a yes/no prompt.
    bool ConfirmInstall(const CiaEntry& cia) {
        u16 installed_version = 0;
        const bool replacing = GetInstalledVersion(cia.program_id, installed_version);
        while (appletMainLoop()) {
            padUpdate(pad_state);
            const u64 down = padGetButtonsDown(pad_state);
            if (down & HidNpadButton_A) {
                return true;
            }
            if (down & HidNpadButton_B) {
                return false;
            }
            Draw();
            DrawConfirmInstall(canvas, cia, replacing, installed_version);
            Present();
        }
        return false;
    }

    // Move the cursor out to the Library/Settings rail
    void EnterRail() {
        focus = Focus::Rail;
        rail_sel = tab;
        drawer_cursor = DrawerIndexFor(tab, settings_page);
        ScrollDrawerIntoView();
    }

    void HandleRail(u64 down, u32 nav) {
        const auto& entries = DrawerEntries();
        const int count = static_cast<int>(entries.size());
        const auto step = [&](int dir) {
            int index = drawer_cursor + dir;
            while (index >= 0 && index < count && entries[index].kind == DrawerKind::Header) {
                index += dir;
            }
            if (index >= 0 && index < count) {
                drawer_cursor = index;
            }
        };
        const int before = drawer_cursor;
        if (nav & DirUp) {
            step(-1);
        }
        if (nav & DirDown) {
            step(+1);
        }
        ScrollDrawerIntoView();
        if (drawer_cursor != before) {
            ShowDrawerPage(drawer_cursor, false); // The page follows the cursor.
        }
        if ((down & HidNpadButton_A) || (nav & DirRight)) {
            ShowDrawerPage(drawer_cursor, true);
            return;
        }
        // B leaves the options: back to the games.
        if (down & HidNpadButton_B) {
            GoHome();
        }
    }

    void ScrollSettingsIntoView() {
        int& scroll = SettingsScroll();
        const int sel = SettingsSel();
        const int top = sel > 0 && settings_rows[sel - 1].is_header ? sel - 1 : sel;
        scroll = std::clamp(scroll, std::max(0, sel - SettingsVisibleRows() + 1), top);
    }

    void OpenLayoutPicker() {
        layout_picker_sel = 0;
        layout_picker_open = true;
    }

    void StepSettingsPage(int dir) {
        int index = static_cast<int>(settings_page);
        for (int i = 0; i < NumCategories; ++i) {
            index = (index + dir + NumCategories) % NumCategories;
            const auto page = static_cast<Category>(index);
            const bool allowed = PerGameOpen() ? CategoryHasOverridables(page)
                                               : advanced_ack || !IsAdvancedCategory(page);
            if (allowed) {
                SetSettingsPage(page);
                drawer_cursor = DrawerIndexFor(Tab::Settings, page);
                ScrollDrawerIntoView();
                return;
            }
        }
    }

    // ---------------------------------------------------------------- the 3D banner
    //
    // The model a 3DS shows above a game's icon, read out of the game and drawn here. One
    // is kept in memory: the selected game's.
    std::shared_ptr<Banner::Model> banner_model;
    std::string banner_path;
    // A drawn frame is kept and shown again until the next is due: the banner is drawn
    // in software, material by material, and need not be redrawn sixty times a second.
    // Two are kept: the window on this console (0) and the other console's screen (1).
    struct BannerFrame {
        const Banner::Model* model{};
        int w{}, h{};
        float at{-1.0f}, yaw{}, pitch{};
        std::vector<u32> pixels;
    };
    BannerFrame banner_frames[2];
    std::string jingle_path; // The game whose jingle was last started.

    // The banner's jingle goes with the banner: once when a game is brought forward, on
    // this console if the banner is what it shows, and on a connected console if the
    // banner is what that one shows. Putting the game back cuts it short.
    void UpdateJingle(const GameEntry* forward) {
        const bool linked = GameShare::LinkState() == 2 && IsLinkBannerOn();
        const bool here = GetForwardView() == 1;
        const Banner::Model* model = forward != nullptr && (here || linked) ? BannerFor(*forward) : nullptr;
        const std::string key = model != nullptr && !model->sound.empty() ? forward->path : std::string{};
        if (key == jingle_path) {
            return;
        }
        jingle_path = key;
        UiSound::StopClip();
        GameShare::StopClip();
        if (key.empty()) {
            return;
        }
        const std::size_t frames = model->sound.size() / 2;
        if (here) {
            UiSound::PlayClip(model->sound.data(), frames, model->sound_rate);
        }
        if (linked) {
            GameShare::PlayClip(model->sound.data(), frames, model->sound_rate);
        }
    }

    const Banner::Model* BannerFor(const GameEntry& game) {
        if (banner_path != game.path) {
            banner_path = game.path;
            banner_model = Banner::Parse(ReadGameBanner(game.path));
        }
        return banner_model.get();
    }

    // Draws the banner into a rectangle of `c`, leaving alone what it does not cover.
    void BlitBanner(Canvas& c, const Banner::Model& model, int x, int y, int w, int h, float yaw,
                    float pitch, int slot) {
        if (w < 16 || h < 16) {
            return;
        }
#if defined(__SWITCH2__)
        const int rw = w, rh = h;
        constexpr float interval = 1.0f / 30.0f;
#else
        // The first Switch draws it at half size, twenty times a second: its processor has
        // the rest of the launcher to draw too.
        const int rw = w / 2, rh = h / 2;
        constexpr float interval = 1.0f / 20.0f;
#endif
        BannerFrame& frame = banner_frames[slot];
        const float t = UiTime();
        if (frame.model != &model || frame.w != rw || frame.h != rh || t < frame.at ||
            t - frame.at >= interval || frame.yaw != yaw || frame.pitch != pitch) {
            frame.model = &model;
            frame.w = rw;
            frame.h = rh;
            frame.at = t;
            frame.yaw = yaw;
            frame.pitch = pitch;
            frame.pixels.assign(static_cast<std::size_t>(rw) * rh, 0);
            // One that has no animation of its own sways a little, so it is seen to be a model.
            const float sway = model.Animated() ? 0.0f : 0.38f * std::sin(t * 0.9f);
            Banner::Render(model, t, yaw + sway, pitch, frame.pixels.data(), rw, rh,
                           MakeColor(16, 18, 24));
        }
        u32* const out = c.Data();
        for (int row = 0; row < h; ++row) {
            const int cy = y + row;
            if (cy < 0 || cy >= c.Height()) {
                continue;
            }
            const u32* src = frame.pixels.data() + static_cast<std::size_t>(std::min(rh - 1, row * rh / h)) * rw;
            u32* dst = out + static_cast<std::size_t>(cy) * c.Width();
            for (int col = 0; col < w; ++col) {
                const int cx = x + col;
                const u32 pixel = src[std::min(rw - 1, col * rw / w)];
                if (pixel != 0 && cx >= 0 && cx < c.Width()) {
                    dst[cx] = pixel;
                }
            }
        }
    }

    // The banner in a window over the shelf, growing as the game is brought forward.
    void DrawBannerPanel(Canvas& c, const Banner::Model& model, float zoom) {
        const float z = zoom * zoom * (3.0f - 2.0f * zoom);
        const int w = static_cast<int>(std::min(g_screen_w - 160, 600) * z);
        const int h = w * 3 / 5; // The proportions of the 3DS's top screen.
        const int x = (g_screen_w - w) / 2;
        const int y = home_layout.shelf_y + (home_layout.shelf_h - h) / 2;
        if (w < 40) {
            return;
        }
        c.FillRoundRect(x - 12, y - 12, w + 24, h + 24, 18, kColSurfaceHi);
        c.FillRoundRect(x, y, w, h, 10, MakeColor(16, 18, 24));
        BlitBanner(c, model, x, y, w, h, shelf_spin_yaw, shelf_spin_pitch, 0);
    }

    // ------------------------------------------------------------ Toronja Link from the library
    //
    // The link to the other console can be made here, before any game: the receiver then
    // works these menus with its buttons and sticks, and shows a companion screen this
    // console draws for it - the games as a grid of icons, a large Play button once one is
    // picked, and in the options what the row in focus does and every value it can take.

    enum class CompKind {
        Game,
        Play,
        Back,
        Flip,
        GridSmaller,
        GridLarger,
        PagePrev,
        PageNext,
        Choose,
        StepDown,
        StepUp,
        PressA,
    };
    struct CompHit {
        int x{}, y{}, w{}, h{};
        CompKind kind{};
        int value{};
        bool Contains(int px, int py) const {
            return px >= x && px < x + w && py >= y && py < y + h;
        }
    };

    bool link_open = false;
    int link_sel = 0;        // 0 direct wireless (the default), 1 the network the console is on.
    int link_seen_state = 0; // To notice a receiver arriving or leaving.
    TapRect link_option_rect[2]{};
    TapRect link_accept_rect{};
    TapRect link_cancel_rect{};
    u64 remote_prev = 0;
    Canvas companion;
    std::vector<CompHit> comp_hits;
    int comp_rows = 3;
    int comp_first_col = 0;
    int comp_cols_visible = 1;
    int comp_seen_selected = -1;
    bool comp_grid_shown = false;
    bool comp_touching = false;
    bool comp_has_press = false;
    CompHit comp_press{};
    int comp_down_x = 0, comp_last_x = 0, comp_last_y = 0;
    u32 comp_hash = 0;
    float comp_sent_at = 0.0f;

    void OpenLink() {
        link_open = true;
        link_sel = 0; // Direct wireless every time; the network is the one to ask for.
    }

    // A dialog or panel that takes the buttons: the companion screen stands aside for it.
    bool DialogOpen() const {
        return info_sheet_open || info_card || update_installed || update_download_active ||
               install_active || confirm || preset_picker_open || country_picker_open ||
               layout_picker_open || remap_open || saves_open || details_open || link_open;
    }

    void HandleLink(u64 down, u32 nav) {
        const int state = GameShare::LinkState();
        if (state == 0 || state == 3) {
            if (nav & (DirUp | DirDown)) {
                link_sel = 1 - link_sel;
            }
            if (down & HidNpadButton_A) {
                if (state == 3) {
                    GameShare::StopLobby();
                }
                GameShare::SetMode(static_cast<int>(link_sel == 0 ? GameShare::Mode::LocalWireless
                                                                  : GameShare::Mode::Network));
                GameShare::StartLobby();
                settings_dirty = true; // GameShare is on now, in that mode: the options say so.
            } else if (down & HidNpadButton_B) {
                if (state == 3) {
                    GameShare::StopLobby();
                    settings_dirty = true;
                }
                link_open = false;
            }
            return;
        }
        if (state == 1) {
            // Waiting. It may be left waiting: the button on the home screen shows it is
            // on, and the other console can come along whenever. A turns it off.
            if (down & HidNpadButton_A) {
                GameShare::StopLobby();
                settings_dirty = true;
                link_open = false;
                ShowNotice("Toronja Link turned off", false);
            } else if (down & HidNpadButton_B) {
                link_open = false;
            }
            return;
        }
        // Connected: A turns it off, B just closes the window.
        if (down & HidNpadButton_A) {
            GameShare::StopLobby();
            settings_dirty = true;
            link_open = false;
            ShowNotice("Toronja Link turned off", false);
        } else if (down & HidNpadButton_B) {
            link_open = false;
        }
    }

    // A receiver arriving or leaving is said out loud, and arriving closes the wait.
    void WatchLink() {
        const int state = GameShare::LinkState();
        if (state == link_seen_state) {
            return;
        }
        if (state == 2) {
            ShowNotice("Toronja Link connected", false);
            link_open = false;
        } else if (link_seen_state == 2 && state == 1) {
            ShowNotice("Toronja Link disconnected: waiting for it again", false);
        }
        link_seen_state = state;
    }

    void DrawLink(Canvas& c) {
        const int state = GameShare::LinkState();
        const bool choosing = state == 0 || state == 3;
        const int w = std::min(680, g_screen_w - 48);
        const int h = choosing ? 372 : 268;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);
        g_font.Draw(c, x + 24, y + 46, "Toronja Link", 24, kColText);
        link_option_rect[0] = link_option_rect[1] = {};
        int hint_y = y + h - 46;
        const char* accept = "Connect";
        const char* cancel = "Close";
        if (choosing) {
            g_font.Draw(c, x + 24, y + 76,
                        state == 3 ? "That connection could not be started here. Choose again:"
                                   : "Play from another console running Toronja Link. Choose how:",
                        17, state == 3 ? kColError : kColTextDim);
            const char* const title[2] = {"Direct wireless", "Local network (Wi-Fi / LAN)"};
            const char* const text[2] = {
                "Console to console, no router. This console's Wi-Fi drops meanwhile.",
                "Both consoles on the same network. Needs one, and adds its delay."};
            for (int i = 0; i < 2; ++i) {
                const int ry = y + 98 + i * 96;
                const bool on = link_sel == i;
                c.FillRoundRect(x + 20, ry, w - 40, 84, 12, on ? kColAccent : kColSurfaceHi);
                const u32 fg = on ? kColOnAccent : kColText;
                g_font.Draw(c, x + 40, ry + 36, title[i], 21, fg);
                g_font.Draw(c, x + 40, ry + 64, g_font.Truncate(text[i], 16, w - 80), 16,
                            on ? kColOnAccent : kColTextDim);
                link_option_rect[i] = {x + 20, ry, w - 40, 84};
            }
        } else if (state == 1) {
            const bool wireless =
                GameShare::GetMode() == static_cast<int>(GameShare::Mode::LocalWireless);
            g_font.Draw(c, x + 24, y + 84,
                        wireless ? "Waiting for the other console (direct wireless)..."
                                 : "Waiting for the other console (local network)...",
                        20, kColText);
            g_font.Draw(c, x + 24, y + 116, "Open Toronja Link on it and choose the same kind of", 17,
                        kColTextDim);
            g_font.Draw(c, x + 24, y + 140, "connection. This window closes when it arrives.", 17,
                        kColTextDim);
            g_font.Draw(c, x + 24, y + 172, "It stays on if you close this: the button shows it waiting.",
                        17, kColAccent);
            accept = "Turn off";
        } else {
            g_font.Draw(c, x + 24, y + 84, "Connected.", 20, kColText);
            g_font.Draw(c, x + 24, y + 116, "The other console works these menus and shows the games.",
                        17, kColTextDim);
            g_font.Draw(c, x + 24, y + 140, "It stays connected when a game starts and when it ends.",
                        17, kColTextDim);
            accept = "Turn off";
        }
        int hx = x + 24;
        const int accept_w = DrawHint(c, hx, hint_y, "A", accept);
        link_accept_rect = {hx - 12, hint_y - 14, accept_w + 24, 54};
        hx += accept_w + 22;
        const int cancel_w = DrawHint(c, hx, hint_y, "B", cancel);
        link_cancel_rect = {hx - 10, hint_y - 14, cancel_w + 24, 54};
    }

    // The receiver's pad: its buttons join this console's, its sticks stand in for these
    // when they are at rest, and its touches go to the companion screen. Returns what it
    // has newly pressed.
    u64 PollRemote(HidAnalogStickState& left) {
        GameShare::RemotePad remote;
        if (!GameShare::IsLobbyOn() || !GameShare::GetRemotePad(remote)) {
            remote_prev = 0;
            if (comp_touching) {
                CompanionTouch(false, 0, 0);
            }
            return 0;
        }
        // Its + and - too. Together they would close Toronja here; the receiver never
        // sends them together, and the check below drops them if it ever did.
        static constexpr u64 map[16] = {
            HidNpadButton_A,    HidNpadButton_B,    HidNpadButton_X,     HidNpadButton_Y,
            HidNpadButton_Up,   HidNpadButton_Down, HidNpadButton_Left,  HidNpadButton_Right,
            HidNpadButton_L,    HidNpadButton_R,    HidNpadButton_Plus,  HidNpadButton_Minus,
            HidNpadButton_ZL,   HidNpadButton_ZR,   HidNpadButton_StickL, HidNpadButton_StickR};
        u64 now = 0;
        for (int bit = 0; bit < 16; ++bit) {
            if (remote.buttons & (1u << bit)) {
                now |= map[bit];
            }
        }
        constexpr u64 both = HidNpadButton_Plus | HidNpadButton_Minus;
        if ((now & both) == both) {
            now &= ~both;
        }
        const u64 pressed = now & ~remote_prev;
        remote_prev = now;
        held |= now;
        constexpr int rest = 9000;
        if (std::abs(left.x) < rest && std::abs(left.y) < rest) {
            left.x = remote.stick_x;
            left.y = remote.stick_y;
        }
        if (std::abs(stick_left.x) < rest && std::abs(stick_left.y) < rest) {
            stick_left.x = remote.stick_x;
            stick_left.y = remote.stick_y;
        }
        if (std::abs(stick_right.x) < rest && std::abs(stick_right.y) < rest) {
            stick_right.x = remote.right_x;
            stick_right.y = remote.right_y;
        }
        CompanionTouch(remote.touching, remote.touch_x * 2, remote.touch_y * 2);
        return pressed;
    }

    void CompanionTouch(bool touching, int x, int y) {
        if (touching) {
            if (!comp_touching) {
                comp_touching = true;
                comp_down_x = x;
                comp_has_press = false;
                for (const CompHit& hit : comp_hits) {
                    if (hit.Contains(x, y)) {
                        comp_press = hit;
                        comp_has_press = true;
                        break;
                    }
                }
            }
            comp_last_x = x;
            comp_last_y = y;
            return;
        }
        if (!comp_touching) {
            return;
        }
        comp_touching = false;
        const int dx = comp_last_x - comp_down_x;
        if (comp_grid_shown && std::abs(dx) > 70) {
            // A swipe across the grid turns its page.
            ActivateCompHit({0, 0, 0, 0, dx < 0 ? CompKind::PageNext : CompKind::PagePrev, 0});
        } else if (comp_has_press && comp_press.Contains(comp_last_x, comp_last_y)) {
            ActivateCompHit(comp_press);
        }
        comp_has_press = false;
    }

    // The row of the options the cursor is on, if there is one to act on.
    const SettingsRow* CompanionRow() {
        if ((tab != Tab::Settings && !PerGameOpen()) || DialogOpen() ||
            (focus == Focus::Rail && !PerGameOpen())) {
            return nullptr;
        }
        const int sel = SettingsSel();
        if (sel < 0 || sel >= static_cast<int>(settings_rows.size()) ||
            settings_rows[sel].is_header) {
            return nullptr;
        }
        return &settings_rows[sel];
    }

    void ActivateCompHit(const CompHit& hit) {
        const int count = static_cast<int>(filtered.size());
        switch (hit.kind) {
        case CompKind::Game:
            if (ShelfMode() && !DialogOpen() && hit.value >= 0 && hit.value < count) {
                selected = hit.value;
                shelf_back = false;
                BringForward(); // Brought forward here; Play starts it.
                UiSound::Play(UiSound::Kind::Select);
            }
            break;
        case CompKind::Play:
            if (ShelfMode() && !DialogOpen() && count > 0) {
                shelf_forward = false;
                pending_launch = games[filtered[selected]].path;
                UiSound::Play(UiSound::Kind::Select);
            }
            break;
        case CompKind::Back:
            shelf_forward = false;
            shelf_back = false;
            UiSound::Play(UiSound::Kind::Back);
            break;
        case CompKind::Flip:
            shelf_back = !shelf_back;
            break;
        case CompKind::GridSmaller:
            comp_rows = std::min(4, comp_rows + 1);
            comp_seen_selected = -1;
            break;
        case CompKind::GridLarger:
            comp_rows = std::max(1, comp_rows - 1);
            comp_seen_selected = -1;
            break;
        case CompKind::PagePrev:
            comp_first_col = std::max(0, comp_first_col - comp_cols_visible);
            break;
        case CompKind::PageNext:
            comp_first_col += comp_cols_visible; // Clamped when drawn.
            break;
        default: {
            const SettingsRow* row = CompanionRow();
            if (row == nullptr) {
                break;
            }
            const bool per_game = PerGameOpen();
            if (hit.kind == CompKind::PressA) {
                if (row->modal != SettingsModal::None) {
                    OpenSettingsModal(row->modal);
                    break;
                }
            }
            if (per_game && row->set_global && row->using_global()) {
                row->set_global(false);
            }
            if (hit.kind == CompKind::Choose) {
                if (row->boolean && row->step) {
                    row->step(hit.value != 0 ? +1 : -1);
                } else if (row->choose) {
                    row->choose(hit.value);
                }
            } else if (hit.kind == CompKind::StepDown && row->step) {
                row->step(-1);
            } else if (hit.kind == CompKind::StepUp && row->step) {
                row->step(+1);
            } else if (hit.kind == CompKind::PressA) {
                CycleSettingsRow(*row);
            }
            (per_game ? per_game_dirty : settings_dirty) = true;
            UiSound::Play(UiSound::Kind::Select);
            break;
        }
        }
    }

    // Draws the companion picture when the receiver is ready for one, and sends it if it
    // differs from the last (or once a second, so the receiver knows we are still here).
    void UpdateCompanion() {
        if (!GameShare::LobbyFrameDue()) {
            return;
        }
        if (companion.Width() != 640 || companion.Height() != 480) {
            companion.Resize(640, 480);
        }
        DrawCompanion(companion);
        u32 hash = 2166136261u;
        const u32* pixels = companion.Data();
        for (int i = 0; i < 640 * 480; i += 3) {
            hash = (hash ^ pixels[i]) * 16777619u;
        }
        const float now = UiTime();
        if (hash == comp_hash && std::abs(now - comp_sent_at) < 1.0f) {
            return;
        }
        comp_hash = hash;
        comp_sent_at = now;
        GameShare::SubmitLobbyFrame(pixels, 640, 480);
    }

    void CompButton(Canvas& c, int x, int y, int w, int h, std::string_view label, int size,
                    bool strong, CompKind kind, int value) {
        const CompHit hit{x, y, w, h, kind, value};
        // Held down it sinks a little, as the 3DS's own buttons do.
        const bool down = comp_touching && comp_has_press && comp_press.kind == kind &&
                          comp_press.value == value && comp_press.x == x && comp_press.y == y;
        const int in = down ? 4 : 0;
        const u32 fill = strong ? kColAccent : kColSurfaceHi;
        c.FillRoundRect(x + in, y + in, w - 2 * in, h - 2 * in, std::min(h / 3, 16),
                        down ? MixColor(fill, MakeColor(0, 0, 0), 0.25f) : fill);
        const std::string text = g_font.Truncate(label, size, w - 20);
        g_font.Draw(c, x + (w - g_font.Measure(text, size)) / 2, CenterBaseline(y, h, size), text,
                    size, strong ? kColOnAccent : kColText);
        comp_hits.push_back(hit);
    }

    void CompMessage(Canvas& c, std::string_view title, std::string_view text) {
        g_font.Draw(c, 24, 130, g_font.Truncate(title, 26, 592), 26, kColText);
        int y = 170;
        for (const std::string& line : WrapLines(g_font, text, 18, 592)) {
            g_font.Draw(c, 24, y, line, 18, kColTextDim);
            y += 26;
        }
    }

    void DrawCompanion(Canvas& c) {
        constexpr int W = 640, H = 480;
        c.Clear(kColBg);
        comp_hits.clear();
        comp_grid_shown = false;
        c.FillRect(0, 0, W, 48, kColRail);
        g_font.Draw(c, 18, 32, "Toronja", 22, kColText);
        const auto header = [&](std::string_view text) {
            g_font.Draw(c, 18 + g_font.Measure("Toronja", 22) + 14, 32, g_font.Truncate(text, 16, 300),
                        16, kColTextDim);
        };

        if (DialogOpen()) {
            header("A window is open");
            CompMessage(c, "Continue on the other console",
                        "A window is open there. The buttons and sticks of this console work it.");
            return;
        }

        if (ShelfMode()) {
            const int count = static_cast<int>(filtered.size());
            if (count == 0) {
                header("Games");
                CompMessage(c, "No games yet", "Add games to the games folder on the other console.");
                return;
            }
            const GameEntry& game = games[filtered[selected]];
            if (shelf_forward) {
                header("Ready to play");
                if (const Banner::Model* banner = IsLinkBannerOn() ? BannerFor(game) : nullptr) {
                    // What the 3DS shows above a chosen game: its banner, moving.
                    c.FillRoundRect(100, 52, 440, 204, 16, MakeColor(16, 18, 24));
                    BlitBanner(c, *banner, 110, 58, 420, 192, 0.0f, 0.0f, 1);
                    const std::string name = g_font.Truncate(game.title, 22, 600);
                    g_font.Draw(c, (W - g_font.Measure(name, 22)) / 2, 286, name, 22, kColText);
                    if (!game.publisher.empty()) {
                        const std::string pub = g_font.Truncate(game.publisher, 15, 600);
                        g_font.Draw(c, (W - g_font.Measure(pub, 15)) / 2, 308, pub, 15, kColTextDim);
                    }
                    CompButton(c, 110, 326, 420, 84, "Play", 36, true, CompKind::Play, 0);
                    CompButton(c, 16, 424, 170, 46, "Back", 19, false, CompKind::Back, 0);
                    return;
                }
                // No banner to read: the icon, alive. It bobs, and a ring breathes behind it.
                const float t = UiTime();
                const int size = 136;
                const int ix = (W - size) / 2;
                const int iy = 70 + static_cast<int>(std::lround(std::sin(t * 2.2f) * 5.0f));
                const float pulse = 0.5f + 0.5f * std::sin(t * 3.0f);
                FillDisc(c, W / 2.0f, iy + size / 2.0f, size * 0.66f + 6.0f * pulse,
                         MixColor(kColAccent, kColBg, 0.72f - 0.14f * pulse));
                c.FillRoundRect(ix - 6, iy - 6, size + 12, size + 12, 18, kColSurfaceHi);
                if (!game.icon.empty() && game.icon_size > 0) {
                    c.BlitIcon(game.icon, game.icon_size, ix, iy, size);
                } else if (!game.title.empty()) {
                    const std::string letter{game.title.substr(0, 1)};
                    g_font.Draw(c, W / 2 - g_font.Measure(letter, 72) / 2, iy + size / 2 + 26, letter,
                                72, kColText);
                }
                int ty = 252;
                const std::vector<std::string> lines = WrapLines(g_font, game.title, 23, 600);
                for (std::size_t i = 0; i < lines.size() && i < 2; ++i) {
                    g_font.Draw(c, (W - g_font.Measure(lines[i], 23)) / 2, ty, lines[i], 23, kColText);
                    ty += 28;
                }
                if (!game.publisher.empty()) {
                    const std::string pub = g_font.Truncate(game.publisher, 16, 600);
                    g_font.Draw(c, (W - g_font.Measure(pub, 16)) / 2, ty - 2, pub, 16, kColTextDim);
                }
                CompButton(c, 110, 326, 420, 84, "Play", 36, true, CompKind::Play, 0);
                CompButton(c, 16, 424, 170, 46, "Back", 19, false, CompKind::Back, 0);
                CompButton(c, 454, 424, 170, 46, "Turn the case", 19, false, CompKind::Flip, 0);
                return;
            }

            // The games as the 3DS shows them: a grid of icons that turns sideways, in a
            // size the two buttons change.
            comp_grid_shown = true;
            header(std::to_string(selected + 1) + " of " + std::to_string(count));
            CompButton(c, W - 108, 6, 46, 36, "-", 24, false, CompKind::GridSmaller, 0);
            CompButton(c, W - 56, 6, 46, 36, "+", 24, false, CompKind::GridLarger, 0);
            constexpr int top = 60, bottom = 414, gap = 10, side = 56;
            const int rows = std::clamp(comp_rows, 1, 4);
            const int cell = std::min((bottom - top - (rows - 1) * gap) / rows, 230);
            const int cols_visible = std::max(1, (W - 2 * side + gap) / (cell + gap));
            // Row by row from the top left, as text is read; a page holds what fits, and
            // the pages turn sideways. comp_first_col counts pages.
            const int per_page = rows * cols_visible;
            const int pages = (count + per_page - 1) / per_page;
            comp_cols_visible = 1; // One page per turn.
            // Follow the cursor when the other console moves it.
            if (selected != comp_seen_selected) {
                comp_seen_selected = selected;
                comp_first_col = selected / per_page;
            }
            comp_first_col = std::clamp(comp_first_col, 0, std::max(0, pages - 1));
            const int first_index = comp_first_col * per_page;
            const int shown = cols_visible;
            const int grid_w = shown * cell + (shown - 1) * gap;
            const int grid_h = rows * cell + (rows - 1) * gap;
            const int x0 = (W - grid_w) / 2;
            const int y0 = top + (bottom - top - grid_h) / 2;
            for (int col = 0; col < shown; ++col) {
                for (int row = 0; row < rows; ++row) {
                    const int index = first_index + row * cols_visible + col;
                    if (index >= count) {
                        continue;
                    }
                    const GameEntry& entry = games[filtered[index]];
                    const int x = x0 + col * (cell + gap), y = y0 + row * (cell + gap);
                    const bool down = comp_touching && comp_has_press &&
                                      comp_press.kind == CompKind::Game && comp_press.value == index;
                    const bool current = index == selected;
                    const int in = down ? 6 : 0;
                    c.FillRoundRect(x + in, y + in, cell - 2 * in, cell - 2 * in, cell / 7,
                                    current ? kColAccent : kColSurface);
                    const int pad = std::max(6, cell / 12) + in;
                    const int isz = cell - 2 * pad;
                    if (!entry.icon.empty() && entry.icon_size > 0) {
                        c.BlitIcon(entry.icon, entry.icon_size, x + pad, y + pad, isz);
                    } else if (!entry.title.empty()) {
                        const std::string letter{entry.title.substr(0, 1)};
                        const int fs = std::max(18, isz / 2);
                        g_font.Draw(c, x + (cell - g_font.Measure(letter, fs)) / 2,
                                    y + cell / 2 + fs / 3, letter, fs,
                                    current ? kColOnAccent : kColText);
                    }
                    if (down) {
                        // Pressed: dimmed until the finger lifts.
                        c.FillRoundRect(x + in, y + in, cell - 2 * in, cell - 2 * in, cell / 7,
                                        MakeColor(0, 0, 0, 0x50));
                    }
                    comp_hits.push_back({x, y, cell, cell, CompKind::Game, index});
                }
            }
            if (comp_first_col > 0) {
                CompButton(c, 6, (top + bottom) / 2 - 40, 42, 80, "<", 26, false, CompKind::PagePrev, 0);
            }
            if (comp_first_col + 1 < pages) {
                CompButton(c, W - 48, (top + bottom) / 2 - 40, 42, 80, ">", 26, false,
                           CompKind::PageNext, 0);
            }
            c.FillRect(0, 424, W, H - 424, kColRail);
            const std::string title = g_font.Truncate(game.title, 20, W - 36);
            g_font.Draw(c, (W - g_font.Measure(title, 20)) / 2, 458, title, 20, kColText);
            return;
        }

        if (tab == Tab::Settings || PerGameOpen()) {
            header(PerGameOpen() ? "Settings for one game" : CategoryName(settings_page));
            const SettingsRow* row = CompanionRow();
            if (row == nullptr) {
                CompMessage(c, PerGameOpen() ? "Game settings" : CategoryName(settings_page),
                            "Choose a page on the other console, then an option: what it does and "
                            "the values it can take show here.");
                return;
            }
            int y = 86;
            for (const std::string& line : WrapLines(g_font, row->label, 24, 600)) {
                g_font.Draw(c, 20, y, line, 24, kColText);
                y += 30;
            }
            const std::string value = row->value ? row->value() : std::string{};
            if (!value.empty()) {
                g_font.Draw(c, 20, y, g_font.Truncate(value, 19, 600), 19, kColAccent);
                y += 30;
            }
            int lines_left = 5;
            for (const std::string& line : WrapLines(g_font, row->description, 16, 600)) {
                if (lines_left-- <= 0) {
                    break;
                }
                g_font.Draw(c, 20, y, line, 16, kColTextDim);
                y += 22;
            }
            if (row->needs_restart) {
                g_font.Draw(c, 20, y + 4, "Takes effect the next time a game starts.", 15,
                            kColWarnText);
                y += 26;
            }
            y = std::max(y + 12, 262);
            if (row->modal != SettingsModal::None) {
                CompButton(c, 170, y + 20, 300, 72, "Open", 26, true, CompKind::PressA, 0);
            } else if (row->boolean) {
                const bool on = row->boolean();
                CompButton(c, 24, y + 20, 286, 72, "Off", 26, !on, CompKind::Choose, 0);
                CompButton(c, 330, y + 20, 286, 72, "On", 26, on, CompKind::Choose, 1);
            } else if (row->choices && row->choose) {
                // Every value it can take; the one set is lit.
                const std::vector<std::string> names = row->choices();
                const int current = row->choice_index ? row->choice_index() : -1;
                const int total = static_cast<int>(names.size());
                const int columns = total > 4 ? 2 : 1;
                const int room = H - 12 - y;
                const int per_column = std::max(1, std::min((total + columns - 1) / columns, room / 44));
                const int capacity = per_column * columns;
                const int first = std::clamp(current - capacity / 2, 0, std::max(0, total - capacity));
                const int bw = columns == 2 ? 290 : 592;
                const int bh = std::min(52, room / per_column - 6);
                for (int i = first; i < total && i < first + capacity; ++i) {
                    const int slot = i - first;
                    const int bx = 24 + (slot % columns) * (bw + 12);
                    const int by = y + (slot / columns) * (bh + 6);
                    CompButton(c, bx, by, bw, bh, names[static_cast<std::size_t>(i)], 18, i == current,
                               CompKind::Choose, i);
                }
            } else if (row->numeric) {
                CompButton(c, 40, y + 20, 150, 72, "-", 34, false, CompKind::StepDown, 0);
                g_font.Draw(c, (W - g_font.Measure(value, 30)) / 2, y + 68, value, 30, kColText);
                CompButton(c, 450, y + 20, 150, 72, "+", 34, false, CompKind::StepUp, 0);
            } else if (row->step) {
                CompButton(c, 170, y + 20, 300, 72, "Change", 26, true, CompKind::PressA, 0);
            }
            return;
        }

        header(tab == Tab::Install ? "Install titles" : tab == Tab::Paths ? "Folders" : "Artic Base");
        CompMessage(c, "Continue on the other console",
                    "This page has nothing to show here. The buttons and sticks of this console "
                    "still work it.");
    }

    // Download Covers Now. Covers already on the card are only fetched again when asked:
    // after a change of quality, or when nothing is missing and the button is pressed anyway.
    void OpenCoverDownload() {
        const std::vector<CoverRequest> requests = CoverRequests();
        const int present = CountCoversPresent(requests);
        const int missing = CountCoversMissing(requests);
        const int stored = CoverStoredQuality();
        const bool other_quality = stored >= 0 && stored != GetCoverQuality();
        if (present == 0) {
            RequestCovers(true); // Nothing to overwrite: it is the same as the other button.
            return;
        }
        const char* quality = GetCoverQuality() != 0 ? "High" : "Standard";
        ConfirmPrompt prompt{
            "Download all the covers again?",
            {other_quality ? std::string{"The covers on the card were downloaded in "} +
                                 (stored != 0 ? "High" : "Standard") + " quality; the setting is now " +
                                 quality + "."
                           : std::string{"This fetches every cover, not only the missing ones."},
             std::to_string(present) + (present == 1 ? " cover" : " covers") +
                 " on the card will be overwritten with " + quality + " quality ones.",
             "Covers GameTDB does not have are left as they are."},
            "",
            "Overwrite",
            [this] { RequestCovers(true, true); },
            {},
        };
        (void)missing;
        confirm = std::move(prompt);
    }

    // Send Covers / Receive Covers: says what is about to happen, or offers to stop.
    void OpenCoverShare(bool send) {
        if (CoverShare::IsActive()) {
            confirm = ConfirmPrompt{
                "Stop the cover transfer?",
                {CoverShare::IsSending() ? "This console is sending covers."
                                         : "This console is waiting for covers.",
                 "Covers that have already arrived are kept."},
                "",
                "Stop",
                [] { CoverShare::Stop(); },
                {},
            };
            return;
        }
        if (send) {
            confirm = ConfirmPrompt{
                "Send covers to another console",
                {"On the other console, choose Receive Covers first.",
                 "If both consoles are on the same network they meet there. Otherwise this",
                 "console joins a direct wireless link the other one opens; its Wi-Fi",
                 "connection drops until the transfer ends."},
                "",
                "Send",
                [] { CoverShare::StartSend(); },
                {},
            };
        } else {
            confirm = ConfirmPrompt{
                "Receive covers from another console",
                {"Start here, then choose Send Covers on the other console.",
                 "This console waits a few seconds on its network, then opens a direct",
                 "wireless link for up to three minutes. Covers of the same name are",
                 "replaced."},
                "",
                "Receive",
                [] { CoverShare::StartReceive(); },
                {},
            };
        }
    }

    void OpenSettingsModal(SettingsModal modal) {
        switch (modal) {
        case SettingsModal::LayoutCycle:
            OpenLayoutPicker();
            break;
        case SettingsModal::ControllerMap:
            OpenRemap();
            break;
        case SettingsModal::LogFilter:
            if (const auto text = PromptSettingText("Log filter", "e.g. *:Info Render:Debug",
                                                    GetLogFilter(), 255)) {
                SetLogFilter(*text);
                settings_dirty = true;
            }
            break;
        case SettingsModal::ResetDefaults:
            OpenPresetPicker();
            break;
        case SettingsModal::ClearShaderCache:
            OpenShaderCacheConfirm();
            break;
        case SettingsModal::CheckForUpdates:
            BeginUpdateCheck(UpdateCheckKind::Manual);
            break;
        case SettingsModal::ReleaseNotes:
            OpenReleaseNotes();
            break;
        case SettingsModal::DownloadMissingCovers:
            if (IsCoverDownloadActive()) {
                ShowNotice("Covers are already being downloaded", false);
            } else {
                RequestCovers(true);
            }
            break;
        case SettingsModal::DownloadCovers:
            if (IsCoverDownloadActive()) {
                ShowNotice("Covers are already being downloaded", false);
            } else {
                OpenCoverDownload();
            }
            break;
        case SettingsModal::SendCovers:
            OpenCoverShare(true);
            break;
        case SettingsModal::ReceiveCovers:
            OpenCoverShare(false);
            break;
        case SettingsModal::Username:
            if (const auto text = PromptSettingText("Username", "Name shown to other consoles",
                                                    GetProfileUsername(), 10)) {
                SetProfileUsername(*text);
                settings_dirty = true;
            }
            break;
        case SettingsModal::Country:
            OpenCountryPicker();
            break;
        case SettingsModal::FixedClock:
            if (const auto text = PromptSettingText("Fixed clock time", "YYYY-MM-DD HH:MM:SS",
                                                    GetFixedClockText(), 19)) {
                if (SetFixedClockText(*text)) {
                    settings_dirty = true;
                } else {
                    ShowNotice("Enter the time as YYYY-MM-DD HH:MM:SS", true);
                }
            }
            break;
        case SettingsModal::InitTicksValue:
            if (const auto text = PromptSettingText("Initial ticks", "CPU tick count",
                                                    GetInitTicksText(), 20)) {
                SetInitTicksText(*text);
                settings_dirty = true;
            }
            break;
        case SettingsModal::ConsoleId:
            OpenConsoleIdConfirm();
            break;
        case SettingsModal::MacAddress:
            OpenMacConfirm();
            break;
        case SettingsModal::UnlinkConsole:
            OpenUnlinkConfirm();
            break;
        case SettingsModal::InstallSecureInfo:
        case SettingsModal::InstallFriendCodeSeed:
        case SettingsModal::InstallOtp:
        case SettingsModal::InstallMovable:
            InstallUniqueData(static_cast<UniqueDataFile>(
                static_cast<int>(modal) - static_cast<int>(SettingsModal::InstallSecureInfo)));
            break;
        case SettingsModal::PcAddress:
            EditPcAddress();
            break;
        default:
            break;
        }
    }

    // Settings > Library & Covers > PC Address. A new address is tried at once when the PC is on.
    void EditPcAddress() {
        const auto text = PromptSettingText("PC address", "192.168.1.20 or 192.168.1.20:28380",
                                            GetPcAddress(), 21);
        if (!text) {
            return;
        }
        if (!text->empty() && !IsValidPcAddress(*text)) {
            ShowNotice("Enter the PC's address on the local network, like 192.168.1.20", true);
            return;
        }
        SetPcAddress(*text);
        settings_dirty = true;
        if (text->empty() || !IsPcSourceOn()) {
            return;
        }
        ShowBusy("Connecting to the PC...");
        if (std::string why; TestPcConnection(why)) {
            ShowNotice("The PC at " + GetPcAddress() + " is serving games", false);
        } else {
            ShowNotice(why, true);
        }
    }

    void OpenCountryPicker() {
        const std::vector<CountryOption>& options = CountryOptions();
        const int current = GetProfileCountry();
        country_sel = 0;
        for (int i = 0; i < static_cast<int>(options.size()); ++i) {
            if (options[i].code == current) {
                country_sel = i;
                break;
            }
        }
        country_scroll = 0;
        country_picker_open = true;
        ScrollCountryIntoView();
    }

    void ScrollCountryIntoView() {
        const int count = static_cast<int>(CountryOptions().size());
        country_scroll = std::clamp(country_scroll, std::max(0, country_sel - kCountryRows + 1),
                                    std::max(0, std::min(country_sel, count - kCountryRows)));
    }

    void HandleCountryPicker(u64 down, u32 nav) {
        const int count = static_cast<int>(CountryOptions().size());
        if (nav & DirUp) {
            country_sel = (country_sel - 1 + count) % count;
        }
        if (nav & DirDown) {
            country_sel = (country_sel + 1) % count;
        }
        // A long list is worth paging through with the shoulders.
        if (down & HidNpadButton_L) {
            country_sel = std::max(0, country_sel - kCountryRows);
        }
        if (down & HidNpadButton_R) {
            country_sel = std::min(count - 1, country_sel + kCountryRows);
        }
        ScrollCountryIntoView();
        if (down & HidNpadButton_A) {
            SetProfileCountry(CountryOptions()[country_sel].code);
            settings_dirty = true;
            country_picker_open = false;
        }
        if (down & HidNpadButton_B) {
            country_picker_open = false;
        }
    }

    void OpenConsoleIdConfirm() {
        confirm = ConfirmPrompt{
            "Generate a new console ID?",
            {"The current virtual console ID is replaced and cannot be",
             "recovered. Some applications react badly to the change."},
            "This can fail on an outdated config save.",
            "Generate",
            [this] {
                RegenerateConsoleId();
                ShowNotice("Console ID regenerated", false);
            }};
    }

    void OpenMacConfirm() {
        confirm = ConfirmPrompt{
            "Generate a new MAC address?",
            {"The current MAC address is replaced with a random one."},
            "Keep the old one if you took it from your own console.",
            "Generate",
            [this] {
                RegenerateMacAddress();
                ShowNotice("MAC address regenerated", false);
            }};
    }

    void OpenUnlinkConfirm() {
        if (!IsConsoleLinked()) {
            ShowNotice("No console is linked", true);
            return;
        }
        confirm = ConfirmPrompt{
            "Unlink this console?",
            {"The OTP, SecureInfo and LocalFriendCodeSeed are removed, your",
             "friend list resets and you are logged out of your NNID/PNID.",
             "System and eShop titles stay locked until you link it again."},
            "Save data is not touched.",
            "Unlink",
            [this] {
                UnlinkConsole();
                SetSettingsPage(settings_page);
                ShowNotice("Console unlinked", false);
            }};
    }

    void InstallUniqueData(UniqueDataFile file) {
        const std::string name{UniqueDataFileName(file)};
        // movable.sed stands apart from the three files that together make a console linked.
        if (file != UniqueDataFile::Movable && IsConsoleLinked()) {
            ShowNotice("Unlink the console before replacing " + name, true);
            return;
        }
        const std::string title = "Select " + name;
        const std::optional<std::string> picked = BrowseForFile(title.c_str(), "sdmc:/");
        if (!picked) {
            return;
        }
        if (InstallUniqueDataFile(file, *picked)) {
            SetSettingsPage(settings_page);
            ShowNotice(name + " installed", false);
        } else {
            ShowNotice("Could not install " + name, true);
        }
    }

    // `nav` moves the cursor; `dpad_nav` is the d-pad-only subset that is allowed to edit a value.
    bool HandleSettings(u64 down, u32 nav, u32 dpad_nav) {
        // X explains the focused option (the right stick does too, and is the only way in
        // the per-game editor, where X switches between the global value and an override).
        if (((down & HidNpadButton_X) && !PerGameOpen()) || (down & HidNpadButton_StickR)) {
            const int index = SettingsSel();
            if (index >= 0 && index < static_cast<int>(settings_rows.size()) &&
                !settings_rows[index].is_header) {
                info_sheet_open = true;
            }
            return false;
        }
        if (down & HidNpadButton_Y) {
            OpenSettingsSearch();
            return false;
        }
        if (down & HidNpadButton_L) {
            StepSettingsPage(-1);
        }
        if (down & HidNpadButton_R) {
            StepSettingsPage(+1);
        }
        if (settings_rows.empty()) {
            if (down & HidNpadButton_B) {
                if (PerGameOpen()) {
                    ClosePerGameSettings();
                } else {
                    EnterRail();
                }
            }
            return false;
        }

        int& sel = SettingsSel();
        if (nav & (DirUp | DirDown)) {
            settings_adjusting = false;
        }
        if (nav & DirUp) {
            sel = SettleSettingsSelection(std::max(0, sel - 1), -1);
        }
        if (nav & DirDown) {
            sel = SettleSettingsSelection(
                std::min(static_cast<int>(settings_rows.size()) - 1, sel + 1), +1);
        }
        ScrollSettingsIntoView();

        const auto back = [this] {
            if (settings_search_open) {
                CloseSettingsSearch();
            } else if (PerGameOpen()) {
                ClosePerGameSettings();
            } else {
                EnterRail();
            }
        };

        const SettingsRow& row = settings_rows[sel];
        (void)dpad_nav;
        if (row.modal != SettingsModal::None) {
            settings_adjusting = false;
            if (down & HidNpadButton_A) {
                OpenSettingsModal(row.modal);
            }
            // Left leaves the page for the list of pages, as B does.
            if ((down & HidNpadButton_B) || ((nav & DirLeft) && !PerGameOpen())) {
                back();
            }
            return false;
        }

        if (PerGameOpen() && (down & HidNpadButton_X) && row.set_global) {
            row.set_global(!row.using_global());
            per_game_dirty = true;
            return false;
        }

        const auto edit = [this, &row](int dir) {
            if (PerGameOpen()) {
                if (row.set_global && row.using_global()) {
                    row.set_global(false);
                }
                row.step(dir);
                per_game_dirty = true;
                return;
            }
            row.step(dir);
            settings_dirty = true;
        };

        // Settings::values is edited live. FlushSettings() only batches the config.ini write.
        //
        // A changes a value: On/Off flips, a list goes to its next entry and round to the
        // first. Left and right move between the list of pages and the page, so they no
        // longer change anything - except on a number, where A first takes hold of it.
        if (settings_adjusting && !row.numeric) {
            settings_adjusting = false;
        }
        if (settings_adjusting) {
            if (nav & DirLeft) {
                edit(-1);
            }
            if (nav & DirRight) {
                edit(+1);
            }
            if (down & (HidNpadButton_A | HidNpadButton_B)) {
                settings_adjusting = false;
            }
            return false;
        }
        if (down & HidNpadButton_A) {
            if (row.numeric) {
                settings_adjusting = true;
                ShowNotice("Left / Right to adjust, A when done", false);
            } else {
                if (PerGameOpen() && row.set_global && row.using_global()) {
                    row.set_global(false);
                }
                CycleSettingsRow(row);
                (PerGameOpen() ? per_game_dirty : settings_dirty) = true;
            }
        }
        if ((down & HidNpadButton_B) || ((nav & DirLeft) && !PerGameOpen())) {
            back();
        }
        return false;
    }

    void HandleLayoutPicker(u64 down, u32 nav) {
        const int count = GetScreenLayoutCount();
        if (nav & DirUp) {
            layout_picker_sel = (layout_picker_sel - 1 + count) % count;
        }
        if (nav & DirDown) {
            layout_picker_sel = (layout_picker_sel + 1) % count;
        }
        if (down & HidNpadButton_A) {
            SetLayoutCycleMask(GetLayoutCycleMask() ^ (1u << layout_picker_sel));
            settings_dirty = true;
        }
        if (down & HidNpadButton_B) {
            layout_picker_open = false;
        }
    }

    void OpenPresetPicker() {
        preset_sel = 0;
        preset_picker_open = true;
    }

    void HandlePresetPicker(u64 down, u32 nav) {
        if (nav & DirUp) {
            preset_sel = (preset_sel - 1 + NumSettingsPresets) % NumSettingsPresets;
        }
        if (nav & DirDown) {
            preset_sel = (preset_sel + 1) % NumSettingsPresets;
        }
        if (down & HidNpadButton_A) {
            OpenResetConfirm(SettingsPresetAt(preset_sel));
        }
        if (down & HidNpadButton_B) {
            preset_picker_open = false;
        }
    }

    void OpenResetConfirm(SettingsPreset preset) {
        const std::string name = SettingsPresetName(preset);
        const bool risky =
            preset != SettingsPreset::Default && preset != SettingsPreset::DefaultNoAsync;
        confirm = ConfirmPrompt{
            "Reset to " + name + " settings?",
            risky ? std::vector<std::string>{"Every setting is reset, then the " + name,
                                             "selected preset is applied. Mappings are reset too."}
                  : std::vector<std::string>{"Every setting returns to its default for this",
                                             "version, with controller mappings included."},
            risky ? "This preset can break some games."
                  : "Your folders, titles, and saves are untouched.",
            "Reset",
            [this, preset] {
                ResetSettings(preset);
                // ResetSettings() has already written the new values out.
                settings_dirty = false;
                preset_picker_open = false;
                ShowNotice("Settings reset to " + std::string{SettingsPresetName(preset)}, false);
            }};
    }

    void OpenShaderCacheConfirm() {
        confirm = ConfirmPrompt{
            "Clear the shader cache?",
            {"Every game's compiled shaders and pipelines will be deleted.",
             "Expect stutter on your next run of a game."},
            "Post-processing shaders are untouched.",
            "Clear",
            [this] {
                const u64 freed = ClearShaderCache();
                RefreshShaderCacheSize();
                SetSettingsPage(settings_page);
                ShowNotice("Shader cache cleared, " + FormatSize(freed) + " freed", false);
            }};
    }

    void HandleConfirm(u64 down) {
        if (down & HidNpadButton_A) {
            // The action outlives the prompt it came from, so it is moved out before closing.
            const std::function<void()> action = std::move(confirm->on_accept);
            confirm.reset();
            action();
            return;
        }
        if (down & HidNpadButton_B) {
            const std::function<void()> cancel = std::move(confirm->on_cancel);
            confirm.reset();
            if (cancel) {
                cancel();
            }
        }
    }

    // True while a check the user asked for is blocking the menu behind its modal.
    bool UpdateModalOpen() const {
        return update_check_active && update_check_kind != UpdateCheckKind::Silent;
    }

    void BeginUpdateCheck(UpdateCheckKind kind) {
        if (update_check_active || update_download_active) {
            if (kind != UpdateCheckKind::Silent) {
                ShowNotice("An update operation is already running", false);
            }
            return;
        }
        if (updater_thread.joinable()) {
            updater_thread.join();
        }
        update_check_active = true;
        update_check_kind = kind;
        updater_done = false;
        updater_cancel = false;
        const UpdateChannel channel = GetUpdateChannel();
        updater_thread = std::thread([this, channel] {
            update_check_result = CheckForUpdate(channel, &updater_cancel);
            updater_done = true;
        });
    }

    void PumpUpdater() {
        if (!updater_done) {
            return;
        }
        updater_done = false;
        if (updater_thread.joinable()) {
            updater_thread.join();
        }

        if (update_check_active) {
            update_check_active = false;
            const UpdateCheckKind kind = update_check_kind;
            update_check_kind = UpdateCheckKind::Silent;
            const bool manual = kind == UpdateCheckKind::Manual;
            if (!update_check_result.current_notes.empty()) {
                CacheReleaseNotes(CurrentVersion(), update_check_result.current_notes);
                FillPendingNotes(update_check_result.current_notes);
            }
            if (kind == UpdateCheckKind::Notes) {
                if (!update_check_result.current_notes.empty()) {
                    OpenReleaseNotesCard(update_check_result.current_notes);
                } else if (update_check_result.status == UpdateCheckStatus::Error) {
                    ShowNotice(update_check_result.error, true);
                } else {
                    ShowNotice("GitHub lists no notes for Toronja " +
                                   std::string{CurrentVersion()},
                               true);
                }
                return;
            }
            if (update_check_result.status == UpdateCheckStatus::Error) {
                if (manual) {
                    OpenUpdateError(update_check_result.error);
                }
                return;
            }
            if (update_check_result.status == UpdateCheckStatus::UpToDate) {
                if (manual) {
                    ShowNotice("Toronja " + std::string{CurrentVersion()} + " is up to date",
                               false);
                }
                return;
            }
            if (!manual && update_check_result.release.tag == GetDismissedUpdateTag()) {
                return;
            }
            OpenUpdateConfirm(update_check_result.release);
            return;
        }

        if (update_download_active) {
            update_download_active = false;
            if (update_install_result.success) {
                // Cached now so the What's New card works offline later.
                CacheReleaseNotes(update_release.tag, update_release.notes);
                DismissUpdateTag("");
                update_installed = true;
            } else {
                OpenUpdateError(update_install_result.error);
            }
        }
    }

    // Puts up the welcome tour on a first run, or the notes for a build the user has just
    // moved onto.
    void ShowStartupCard() {
        const std::string current = CurrentVersion();
        const std::string previous = GetLastSeenVersion();
        if (previous == current) {
            return;
        }
        RecordSeenVersion(current);
        const bool first_run = previous.empty() && GetLaunchCount() <= 1;
        if (!first_run && !IsWhatsNewCardEnabled()) {
            return;
        }
        if (first_run) {
            info_card = BuildWelcomeCard();
            return;
        }
        update_from_version = previous;
        OpenWhatsNewCard();
    }

    std::string NotesHeading() const {
        return update_from_version.empty() ? "Release notes"
                                           : "Updated from " + update_from_version;
    }

    void OpenWhatsNewCard() {
        const int max_w = InfoCardTextW();
        InfoCard card;
        card.title = "What's New in Toronja " + std::string{CurrentVersion()};
        // From the changelog compiled into this build, every version since the one that
        // was installed: nothing is fetched, a console need not be online for it.
        card.pages =
            PaginateNotes(EmbeddedChangelogSince(update_from_version), NotesHeading(), max_w);
        if (card.pages.empty()) {
            card.pages.push_back(MakeInfoPage(
                NotesHeading(),
                {"Toronja is now on " + std::string{CurrentVersion()} + "."}, max_w));
        }
        card.pages.push_back(MakeAboutPage(max_w));
        info_card = std::move(card);
    }

    // Swaps the placeholder page of an open What's New card for the notes the startup check
    // brought back, leaving the about page where it is.
    void FillPendingNotes(const std::string& notes) {
        if (!info_card || !info_card_notes_pending) {
            return;
        }
        info_card_notes_pending = false;
        std::vector<InfoPage> pages = PaginateNotes(notes, NotesHeading(), InfoCardTextW());
        if (pages.empty()) {
            return;
        }
        pages.push_back(info_card->pages.back());
        info_card->pages = std::move(pages);
        info_card->page = 0;
    }

    void OpenReleaseNotesCard(const std::string& notes) {
        InfoCard card;
#if defined(__SWITCH2__) && defined(DEKOPON_UPSTREAM_VERSION)
        card.title = "Toronja for Switch 2 " + std::string{CurrentVersion()} +
                     " (based on Dekopon " DEKOPON_UPSTREAM_VERSION ")";
#elif defined(DEKOPON_UPSTREAM_VERSION)
        card.title = "Toronja " + std::string{CurrentVersion()} +
                     " (based on Dekopon " DEKOPON_UPSTREAM_VERSION ")";
#else
        card.title = "Toronja " + std::string{CurrentVersion()};
#endif
        card.pages = PaginateNotes(notes, "Release notes", InfoCardTextW());
        if (card.pages.empty()) {
            ShowNotice("This release has no notes", false);
            return;
        }
        info_card = std::move(card);
    }

    void OpenReleaseNotes() {
        // The whole changelog, compiled into the build.
        OpenReleaseNotesCard(EmbeddedChangelog());
    }

    void HandleInfoCard(u64 down, u32 nav) {
        const int last = static_cast<int>(info_card->pages.size()) - 1;
        int page = info_card->page;
        if ((nav & DirLeft) || (down & HidNpadButton_L)) {
            --page;
        }
        if ((nav & DirRight) || (down & HidNpadButton_R)) {
            ++page;
        }
        info_card->page = std::clamp(page, 0, last);
        if (down & (HidNpadButton_A | HidNpadButton_B)) {
            info_card.reset();
            info_card_notes_pending = false;
        }
    }

    void OpenUpdateConfirm(const UpdateRelease& release) {
        update_release = release;
        const std::string kind = release.prerelease ? "prerelease" : "stable release";
        confirm = ConfirmPrompt{
            "Update Toronja to " + release.tag + '?',
            {"Installed: " + std::string{CurrentVersion()},
             "Available: " + release.tag + " (" + kind + ")",
             "The running app will be replaced after verification."},
            "The current NRO is retained as a .backup file.",
            "Update",
            [this, release] { StartUpdate(release); },
            [tag = release.tag] { DismissUpdateTag(tag); }};
    }

    void StartUpdate(const UpdateRelease& release) {
        if (updater_thread.joinable()) {
            updater_thread.join();
        }
        update_release = release;
        update_downloaded = 0;
        update_total = release.size;
        updater_done = false;
        update_download_active = true;
        updater_thread = std::thread([this, release] {
            update_install_result = InstallUpdate(
                release, GetUpdaterExecutablePath(), [this](std::uint64_t downloaded,
                                                            std::uint64_t total) {
                    update_downloaded = downloaded;
                    if (total != 0) {
                        update_total = total;
                    }
                });
            updater_done = true;
        });
    }

    // Chainloads the NRO that was just installed.
    void QueueUpdatedRelaunch() {
        const std::string& path = GetUpdaterExecutablePath();
        if (path.empty() || !envHasNextLoad()) {
            return;
        }
        envSetNextLoad(path.c_str(), path.c_str());
    }

    void OpenUpdateError(const std::string& error) {
        std::vector<std::string> lines;
        constexpr std::size_t line_length = 66;
        for (std::size_t pos = 0; pos < error.size(); pos += line_length) {
            lines.push_back(error.substr(pos, line_length));
        }
        if (lines.empty()) {
            lines.emplace_back("The update operation failed for an unknown reason.");
        }
        confirm = ConfirmPrompt{"Update failed", std::move(lines),
                                "The installed NRO was not changed.", "Close", [] {}};
    }

    void OpenPerGameSettings() {
        if (filtered.empty()) {
            return;
        }
        zoom_facts_stale = true; // The zoom's Settings line may say something else after.
        const GameEntry& game = games[filtered[selected]];
        if (game.program_id == 0) {
            ShowNotice("This title has no title ID to attach settings to", true);
            return;
        }
        FlushSettings();
        details_open = false;
        focus = Focus::Content;
        per_game_id = game.program_id;
        per_game_title = game.title;
        per_game_dirty = false;
        per_game_sel.fill(0);
        per_game_scroll.fill(0);
        per_game_return_page = settings_page;
        ApplyPerGameConfig(per_game_id);
        SetSettingsPage(CategoryHasOverridables(settings_page) ? settings_page
                                                               : FirstOverridablePage());
    }

    void ClosePerGameSettings() {
        if (per_game_dirty) {
            SavePerGameConfig();
            ShowNotice(CountPerGameOverrides() == 0
                           ? "Cleared the settings for " + per_game_title
                           : "Saved settings for " + per_game_title,
                       false);
        }
        ClearPerGameConfig();
        per_game_id = 0;
        per_game_title.clear();
        per_game_dirty = false;
        settings_search_open = false;
        settings_rows.clear();
        settings_page = per_game_return_page;
    }

    void OpenRemap() {
        remap_sel = 0;
        remap_scroll = 0;
        remap_open = true;
    }

    void CloseRemap() {
        remap_open = false;
        // Rebuild the guest input profile and persist.
        ApplyButtonMappings();
        SaveConfig();
    }

    void ScrollRemapIntoView() {
        remap_scroll =
            std::clamp(remap_scroll, std::max(0, remap_sel - RemapVisibleRows() + 1), remap_sel);
    }

    // Cycles the physical Switch button bound to `control` by `dir`.
    void StepRemapMapping(MappableControl control, int dir) {
        const int cur = static_cast<int>(GetMapping(control));
        const int next = (cur + dir + NumBindingChoices) % NumBindingChoices;
        SetMapping(control, static_cast<InputButton>(next));
    }

    void HandleRemap(u64 down, u32 nav, u32 dpad_nav) {
        if (nav & DirUp) {
            remap_sel = (remap_sel - 1 + NumMappableControls) % NumMappableControls;
        }
        if (nav & DirDown) {
            remap_sel = (remap_sel + 1) % NumMappableControls;
        }
        ScrollRemapIntoView();

        const auto control = static_cast<MappableControl>(remap_sel);
        if (dpad_nav & DirLeft) {
            StepRemapMapping(control, -1);
        }
        if ((dpad_nav & DirRight) || (down & HidNpadButton_A)) {
            StepRemapMapping(control, +1);
        }
        if (down & HidNpadButton_X) {
            SetMapping(control, InputButton::None);
        }
        if (down & HidNpadButton_Y) {
            SetMapping(control, DefaultMapping(control));
        }
        if (down & HidNpadButton_B) {
            CloseRemap();
        }
    }

    bool HandlePaths(u64 down, u32 nav) {
        if (nav & DirUp) {
            paths_sel = std::max(0, paths_sel - 1);
        }
        if (nav & DirDown) {
            paths_sel = std::min(PathRowCount - 1, paths_sel + 1);
        }
        if (paths_sel == PathRowRecursive) {
            if (nav & DirLeft) {
                paths.scan_recursive = false;
                paths_dirty = true;
            }
            if (nav & DirRight) {
                paths.scan_recursive = true;
                paths_dirty = true;
            }
            if (down & HidNpadButton_A) {
                paths.scan_recursive = !paths.scan_recursive;
                paths_dirty = true;
            }
        } else if (down & HidNpadButton_A) {
            PickFolder(paths_sel);
        }
        if (down & HidNpadButton_Y) {
            ResetToDefault(paths_sel);
        }
        if (down & HidNpadButton_B) {
            EnterRail();
        }
        return false;
    }

    bool EditArticAddress() {
        const std::optional<std::string> address = PromptArticAddress(GetArticBaseAddress());
        if (!address) {
            return false;
        }
        if (!IsValidArticAddress(*address)) {
            ShowNotice("Enter the 3DS' IP address followed by :port", true);
            return false;
        }
        SetArticBaseAddress(*address);
        return true;
    }

    bool EnsureArticAddress() {
        if (IsValidArticAddress(GetArticBaseAddress())) {
            return true;
        }
        return EditArticAddress();
    }

    bool ConfirmArticSetup(bool old3ds, bool replacing) {
        while (appletMainLoop()) {
            padUpdate(pad_state);
            const u64 down = padGetButtonsDown(pad_state);
            if (down & HidNpadButton_A) {
                return true;
            }
            if (down & HidNpadButton_B) {
                return false;
            }
            Draw();
            DrawArticSetupConfirm(canvas, old3ds, replacing);
            Present();
        }
        return false;
    }

    bool ActivateArtic(MenuResult& result) {
        if (artic_sel == ArticRowAddress) {
            EditArticAddress();
            return false;
        }
        if (artic_sel == ArticRowController) {
            SetUseArticBaseController(!GetUseArticBaseController());
            return false;
        }
        const bool old3ds = artic_sel == ArticRowOld3ds;
        if (artic_sel == ArticRowNew3ds && !artic_install_state.old3ds) {
            ShowNotice("Old 3DS system files must be set up first", true);
            return false;
        }
        if (!EnsureArticAddress()) {
            return false;
        }
        if (artic_sel == ArticRowConnect) {
            result = {MenuAction::Launch, "articbase://" + GetArticBaseAddress()};
            return true;
        }

        const bool replacing =
            old3ds ? artic_install_state.old3ds : artic_install_state.new3ds;
        if (!ConfirmArticSetup(old3ds, replacing)) {
            return false;
        }

        ShowBusy("Preparing system-file setup...");
        PrepareSystemFileSetup(old3ds ? SystemFileSetupMode::Old3ds
                                     : SystemFileSetupMode::New3ds);
        result = {MenuAction::Launch,
                  std::string{old3ds ? "articinio://" : "articinin://"} +
                      GetArticBaseAddress()};
        return true;
    }

    bool HandleArtic(u64 down, u32 nav, MenuResult& result) {
        if (nav & DirUp) {
            artic_sel = std::max(0, artic_sel - 1);
        }
        if (nav & DirDown) {
            artic_sel = std::min(ArticRowCount - 1, artic_sel + 1);
        }
        if (down & HidNpadButton_A) {
            return ActivateArtic(result);
        }
        if (down & HidNpadButton_B) {
            EnterRail();
        }
        return false;
    }

    std::string& PathRowValue(int row) {
        switch (row) {
        case PathRowUserDir:
            return paths.user_dir;
        case PathRowRomsDir2:
            return paths.roms_dir_2;
        default:
            return paths.roms_dir;
        }
    }

    void PickFolder(int row) {
        std::string& current = PathRowValue(row);
        // An unset second folder starts the browse next to the first one.
        const std::optional<std::string> picked =
            BrowseForFolder(current.empty() ? paths.roms_dir : current);
        if (!picked) {
            return;
        }
        current = *picked;
        paths_dirty = true;
        RefreshRomsDir2Presence();
    }

    void RefreshRomsDir2Presence() {
        roms_dir_2_present = DirectoryExists(paths.roms_dir_2);
    }

    void ResetToDefault(int row) {
        switch (row) {
        case PathRowUserDir:
            paths.user_dir = GetDefaultUserDir();
            break;
        case PathRowRomsDir:
            paths.roms_dir = GetDefaultRomsDir(paths.user_dir);
            break;
        case PathRowRomsDir2:
            paths.roms_dir_2.clear();
            break;
        default:
            paths.scan_recursive = true;
            break;
        }
        paths_dirty = true;
    }

    void EnsureVisible(const Grid& grid) {
        if (filtered.empty()) {
            return;
        }
        const int row = selected / grid.cols;
        if (row < scroll_row) {
            scroll_row = row;
        } else if (row >= scroll_row + grid.visible_rows) {
            scroll_row = row - grid.visible_rows + 1;
        }
    }

    void HandleTouch() {
        HidTouchScreenState ts{};
        if (hidGetTouchScreenStates(&ts, 1) == 0 || ts.count == 0) {
            touch_was_down = false;
            if (shelf_touch) {
                shelf_touch = false;
                if (ShelfMode()) {
                    ShelfTouchUp();
                }
            }
            return;
        }
        // The panel is never rotated, so a contact has to be turned onto the canvas.
        const int px = static_cast<int>(ts.touches[0].x);
        const int py = static_cast<int>(ts.touches[0].y);
        int tx = px;
        int ty = py;
        switch (g_rotation) {
        case 90:
            tx = py;
            ty = g_screen_h - 1 - px;
            break;
        case 180:
            tx = g_screen_w - 1 - px;
            ty = g_screen_h - 1 - py;
            break;
        case 270:
            tx = g_screen_w - 1 - py;
            ty = px;
            break;
        default:
            break;
        }
        if (ShelfMode()) {
            // The shelf acts when the finger is lifted (nx2-flow's way): a tap where it
            // touched, or, if it slid from side to side, a turn of the shelf.
            if (!touch_was_down) {
                shelf_touch = true;
                shelf_touch_x0 = tx;
                shelf_touch_y0 = ty;
            }
            touch_was_down = true;
            if (shelf_touch) {
                shelf_touch_x = tx;
                shelf_touch_y = ty;
            }
            return;
        }
        shelf_touch = false;
        if (touch_was_down) {
            return; // Act on the initial contact only.
        }
        touch_was_down = true;
        if (tx < kRailW) {
            if (const int hit = DrawerHitTest(ty, drawer_scroll); hit >= 0) {
                ActivateDrawer(hit);
            }
            return;
        }
        if (tab == Tab::Library) {
            const Grid grid = ComputeGrid();
            for (int i = 0; i < static_cast<int>(filtered.size()); ++i) {
                int tile_x, tile_y;
                if (!TileRect(grid, i, tile_x, tile_y)) {
                    continue;
                }
                if (tx >= tile_x && tx < tile_x + kTileW && ty >= tile_y &&
                    ty < tile_y + kTileH) {
                    if (selected == i) {
                        pending_launch = games[filtered[i]].path; // Second tap launches.
                    }
                    selected = i;
                    EnsureVisible(grid);
                    break;
                }
            }
        } else if (tab == Tab::Install) {
            const int row = install_scroll + (ty - kInstallTop) / kInstallRowH;
            if (ty >= kInstallTop && ty < ContentBottom() && row < InstallRowCount()) {
                install_sel = row;
            }
        } else if (tab == Tab::Settings) {
            const int visible = (ty - kSettingsTop) / kSettingsRowStride;
            const int row = SettingsScroll() + visible;
            if (ty >= kSettingsTop && visible < SettingsVisibleRows() && row >= 0 &&
                row < static_cast<int>(settings_rows.size()) && !settings_rows[row].is_header) {
                SettingsSel() = row;
                if (settings_rows[row].modal != SettingsModal::None) {
                    OpenSettingsModal(settings_rows[row].modal);
                } else {
                    const SettingsRow& touched = settings_rows[row];
                    if (touched.boolean) {
                        touched.step(touched.boolean() ? -1 : +1);
                    } else {
                        touched.step(tx > kContentX + ContentW() / 2 ? +1 : -1);
                    }
                    settings_dirty = true;
                }
            }
        } else if (tab == Tab::Paths) {
            for (int i = 0; i < PathRowCount; ++i) {
                const int y = PathRowTop(i);
                if (ty < y || ty >= y + PathRowHeight(i)) {
                    continue;
                }
                paths_sel = i;
                if (i == PathRowRecursive) {
                    paths.scan_recursive = !paths.scan_recursive;
                    paths_dirty = true;
                } else {
                    PickFolder(i);
                }
                break;
            }
        } else {
            constexpr int row_top = kContentTop + 112;
            constexpr int row_stride = 78;
            const int row = (ty - row_top) / row_stride;
            if (ty >= row_top && row >= 0 && row < ArticRowCount) {
                if (artic_sel == row) {
                    MenuResult result;
                    if (ActivateArtic(result)) {
                        pending_launch = std::move(result.path);
                    }
                } else {
                    artic_sel = row;
                }
            }
        }
    }

    // Screen rect of filtered tile `i` given the current scroll.
    bool TileRect(const Grid& grid, int i, int& out_x, int& out_y) {
        const int row = i / grid.cols;
        const int col = i % grid.cols;
        const int y = grid.top + (row - scroll_row) * (kTileH + kTileGap);
        if (row < scroll_row || row >= scroll_row + grid.visible_rows) {
            return false;
        }
        out_x = grid.start_x + col * (kTileW + kTileGap);
        out_y = y;
        return true;
    }

    // Modal folder picker. Blocks until a folder is chosen or the user backs out.
    // An empty `dir` lists the mounted devices, which is the only way onto storage other
    // than the SD card.
    std::optional<std::string> BrowseForFolder(const std::string& start) {
        return Browse("Select folder", start, false);
    }

    std::optional<std::string> BrowseForFile(const char* title, const std::string& start) {
        return Browse(title, start, true);
    }

    // The shared folder/file browser. In file mode the files in the current folder are listed
    // below its subfolders and A returns one; in folder mode + returns the folder itself.
    std::optional<std::string> Browse(const char* title, const std::string& start, bool pick_file) {
        std::string dir = EnsureDirectory(start) ? start : std::string{"sdmc:/"};
        std::vector<DirEntry> entries = ListSubdirectories(dir);
        std::vector<FileEntry> files = pick_file ? ListFilesIn(dir) : std::vector<FileEntry>{};
        int sel = 0;
        int scroll = 0;
        Repeater rep;

        auto Enter = [&](const std::string& next, const std::string& highlight) {
            dir = next;
            entries = dir.empty() ? ListDevices() : ListSubdirectories(dir);
            files = pick_file && !dir.empty() ? ListFilesIn(dir) : std::vector<FileEntry>{};
            const int base = dir.empty() ? 0 : 1;
            sel = 0;
            scroll = 0;
            for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
                if (entries[i].path == highlight) {
                    sel = i + base;
                    break;
                }
            }
        };

        while (appletMainLoop()) {
            padUpdate(pad_state);
            const u64 down = padGetButtonsDown(pad_state);
            const HidAnalogStickState ls = padGetStickPos(pad_state, 0);
            constexpr int dz = 12000;
            const u64 held_now = padGetButtons(pad_state);
            const u32 nav = rep.Step(((down & HidNpadButton_Up) ? DirUp : 0) |
                                         ((down & HidNpadButton_Down) ? DirDown : 0),
                                     ((held_now & HidNpadButton_Up) || ls.y > dz ? DirUp : 0) |
                                         ((held_now & HidNpadButton_Down) || ls.y < -dz ? DirDown : 0));

            const std::string parent = dir.empty() ? "" : ParentDirectory(dir);
            // Row 0 is ".." everywhere but the device list, which a device root steps up into.
            const int base = dir.empty() ? 0 : 1;
            const int dirs = static_cast<int>(entries.size());
            const int count = dirs + static_cast<int>(files.size()) + base;
            sel = std::clamp(sel, 0, std::max(0, count - 1));

            if (nav & DirUp) {
                sel = std::max(0, sel - 1);
            }
            if (nav & DirDown) {
                sel = std::min(std::max(0, count - 1), sel + 1);
            }
            scroll = std::clamp(scroll, std::max(0, sel - BrowseRows() + 1),
                                std::max(0, std::min(sel, count - BrowseRows())));
            if (down & HidNpadButton_A) {
                if (base == 1 && sel == 0) {
                    Enter(parent, dir);
                } else if (sel - base < dirs) {
                    Enter(entries[sel - base].path, "");
                } else {
                    return files[sel - base - dirs].path;
                }
            }
            if (down & HidNpadButton_B) {
                if (dir.empty()) {
                    return std::nullopt;
                }
                Enter(parent, dir);
            }
            if (down & HidNpadButton_Y) {
                return std::nullopt;
            }
            if (!pick_file && (down & HidNpadButton_Plus) && !dir.empty()) {
                return dir;
            }

            DrawBrowser(title, dir, entries, files, sel, scroll, pick_file);
            Present();
        }
        return std::nullopt;
    }

    void DrawBrowser(const char* title, const std::string& dir,
                     const std::vector<DirEntry>& entries, const std::vector<FileEntry>& files,
                     int sel, int scroll, bool pick_file) {
        Canvas& c = canvas;
        c.Clear(kColBg);

        const bool devices = dir.empty();
        g_font.Draw(c, 40, 44, devices ? "Select device" : title, 28, kColText);
        g_font.Draw(c, 40, 76,
                    devices ? std::string{"Mounted devices"}
                            : g_font.TruncateFront(dir, 20, g_screen_w - 80),
                    20, kColAccent);
        c.FillRect(40, 96, g_screen_w - 80, 1, kColRail);

        const bool has_parent = !devices;
        const int base = has_parent ? 1 : 0;
        const int dirs = static_cast<int>(entries.size());
        const int count = dirs + static_cast<int>(files.size()) + base;

        if (count == 0) {
            g_font.Draw(c, 52, kBrowseTop + 30, pick_file ? "Nothing here" : "No subfolders here",
                        20, kColTextDim);
        }
        for (int i = scroll; i < std::min(count, scroll + BrowseRows()); ++i) {
            const int y = kBrowseTop + (i - scroll) * kBrowseRowH;
            if (i == sel) {
                c.FillRoundRect(32, y, g_screen_w - 64, kBrowseRowH - 4, 8, kColSurfaceHi);
                c.FillRoundRect(32, y + 8, 4, kBrowseRowH - 20, 2, kColAccent);
            }
            const bool up = has_parent && i == 0;
            const bool is_dir = up || i - base < dirs;
            const std::string name = up      ? ".."
                                     : is_dir ? entries[i - base].name + "/"
                                              : files[i - base - dirs].name;
            g_font.Draw(c, 52, CenterBaseline(y, kBrowseRowH - 4, 20),
                        g_font.Truncate(name, 20, g_screen_w - 128), 20,
                        up ? kColTextDim : kColText);
        }
        DrawListScrollbar(c, g_screen_w - 20, kBrowseTop, BrowseRows(), kBrowseRowH, count, scroll);

        c.FillRect(0, ContentBottom(), g_screen_w, kHintH, kColHintBar);
        c.FillRect(0, ContentBottom(), g_screen_w, 1, kColRail);
        int hx = 40;
        const int hy = ContentBottom() + (kHintH - 26) / 2;
        hx += DrawHint(c, hx, hy, "A", pick_file ? "Open / Select" : "Open") + 22;
        hx += DrawHint(c, hx, hy, "B", has_parent ? "Up" : "Cancel") + 22;
        if (!devices && !pick_file) {
            hx += DrawHint(c, hx, hy, "+", "Select this folder") + 22;
        }
        DrawHint(c, hx, hy, "Y", "Cancel");
    }

    void DrawPathsPage(Canvas& c) {
        DrawHeader(c, "");
        const bool content_focus = focus == Focus::Content;
        const int x = kContentX + 24;
        const int w = ContentW() - 48;
        for (int i = 0; i < PathRowCount; ++i) {
            const int y = PathRowTop(i);
            const int h = PathRowHeight(i);
            const bool on = i == paths_sel;
            if (on) {
                c.FillRoundRect(x, y, w, h, 10, content_focus ? kColSurfaceHi : kColSurface);
                c.FillRoundRect(x, y + 8, 4, h - 16, 2, content_focus ? kColAccent : kColBadge);
            }
            if (i == PathRowRecursive) {
                g_font.Draw(c, x + 20, CenterBaseline(y, h, 22), PathRowLabel(i), 22, kColText);
                const char* value = paths.scan_recursive ? "On" : "Off";
                const int vw = g_font.Measure(value, 22);
                g_font.Draw(c, x + w - 24 - vw, CenterBaseline(y, h, 22), value, 22,
                            on && content_focus ? kColAccent : kColTextDim);
                continue;
            }
            g_font.Draw(c, x + 20, y + 30, PathRowLabel(i), 22, kColText);
            const std::string& dir = PathRowValue(i);
            const std::string value =
                dir.empty() ? std::string{"Not set"} : g_font.TruncateFront(dir, 18, w - 44);
            g_font.Draw(c, x + 20, y + 58, value, 18,
                        on && content_focus ? kColAccent : kColTextDim);
        }

        int y = PathRowTop(PathRowCount - 1) + PathRowHeight(PathRowCount - 1) + 30;
        if (RestartPending()) {
            g_font.Draw(c, x + 20, y, "Restart Toronja to move to the new folder.", 18, kColAccent);
            y += 26;
        }
        if (!paths.roms_dir_2.empty() && !roms_dir_2_present) {
            g_font.Draw(c, x + 20, y, "The second ROM folder is not reachable right now.", 18,
                        kColTextDim);
            y += 26;
        }

        if (focus == Focus::Rail) {
            DrawRailHints(c);
        } else {
            int hx = HintX();
            const int hy = ContentBottom() + (kHintH - 26) / 2;
            hx +=
                DrawHint(c, hx, hy, "A", paths_sel == PathRowRecursive ? "Toggle" : "Browse") + 22;
            hx += DrawHint(c, hx, hy, "Y", paths_sel == PathRowRomsDir2 ? "Clear" : "Default") + 22;
            hx += DrawHint(c, hx, hy, "B", "Menu") + 22;
            DrawHint(c, hx, hy, "+ -", "Exit");
        }
    }

    void DrawArticPage(Canvas& c) {
        DrawHeader(c, "3DS connectivity");
        const bool content_focus = focus == Focus::Content;
        const int x = kContentX + 24;
        const int w = ContentW() - 48;

        g_font.Draw(c, x + 12, kContentTop + 30,
                    "Run Artic Base or Azahar Artic Setup Tool on a 3DS on this network.", 18,
                    kColTextDim);

        constexpr int row_top = kContentTop + 112;
        constexpr int row_h = 68;
        constexpr int row_stride = 78;
        for (int i = 0; i < ArticRowCount; ++i) {
            const int y = row_top + i * row_stride;
            const bool on = i == artic_sel;
            if (on) {
                c.FillRoundRect(x, y, w, row_h, 10,
                                content_focus ? kColSurfaceHi : kColSurface);
                c.FillRoundRect(x, y + 8, 4, row_h - 16, 2,
                                content_focus ? kColAccent : kColBadge);
            }

            const char* label = "";
            std::string value;
            u32 value_color = on && content_focus ? kColAccent : kColTextDim;
            switch (i) {
            case ArticRowAddress:
                label = "Server Address";
                value = GetArticBaseAddress().empty() ? "Not set" : GetArticBaseAddress();
                break;
            case ArticRowConnect:
                label = "Connect to Artic Base";
                value = "Play a game off a real 3DS";
                break;
            case ArticRowOld3ds:
                label = "Set Up Old 3DS System Files";
                value = artic_install_state.old3ds ? "Installed! Select to reinstall" : "Ready";
                break;
            case ArticRowNew3ds:
                label = "Set Up New 3DS System Files";
                if (!artic_install_state.old3ds) {
                    value = "Old 3DS setup required first";
                    value_color = kColError;
                } else {
                    value = artic_install_state.new3ds ? "Installed! Select to reinstall"
                                                      : "Ready";
                }
                break;
            default:
                label = "Use Real 3DS as a Controller";
                value = GetUseArticBaseController() ? "On" : "Off";
                break;
            }
            g_font.Draw(c, x + 20, y + 27, label, 21, kColText);
            g_font.Draw(c, x + 20, y + 52, g_font.Truncate(value, 17, w - 44), 17, value_color);
        }

        g_font.Draw(c, x + 12, ContentBottom() - 30,
                    "System setup installs unique console data. Keep your Toronja folder private.",
                    16, kColTextDim);

        if (focus == Focus::Rail) {
            DrawRailHints(c);
        } else {
            const char* action = "Select";
            if (artic_sel == ArticRowAddress) {
                action = "Edit";
            } else if (artic_sel == ArticRowConnect) {
                action = "Connect";
            } else if (artic_sel == ArticRowOld3ds || artic_sel == ArticRowNew3ds) {
                action = "Set Up";
            } else if (artic_sel == ArticRowController) {
                action = "Toggle";
            }
            int hx = HintX();
            const int hy = ContentBottom() + (kHintH - 26) / 2;
            hx += DrawHint(c, hx, hy, "A", action) + 22;
            hx += DrawHint(c, hx, hy, "B", "Menu") + 22;
            DrawHint(c, hx, hy, "+ -", "Exit");
        }
    }

    void DrawArticSetupConfirm(Canvas& c, bool old3ds, bool replacing) {
        const int w = std::min(760, g_screen_w - 48);
        constexpr int h = 326;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        const std::string title =
            std::string{replacing ? "Reinstall " : "Set up "} +
            (old3ds ? "Old 3DS system files?" : "New 3DS system files?");
        g_font.Draw(c, x + 28, y + 44, title, 24, kColText);
        g_font.Draw(c, x + 28, y + 82,
                    "This connects to Azahar Artic Setup Tool and installs system titles", 18,
                    kColTextDim);
        g_font.Draw(c, x + 28, y + 108,
                    "and console specific data from the real 3DS into this Toronja folder.", 18,
                    kColTextDim);
        g_font.Draw(c, x + 28, y + 148,
                    "Do not share the folder after setup. Do not take both systems online", 18,
                    kColError);
        g_font.Draw(c, x + 28, y + 174,
                    "at the same time. The selected set of system titles will be replaced.", 18,
                    kColError);
        g_font.Draw(c, x + 28, y + 214,
                    "Both setup modes work from either Old or New 3DS hardware.", 18, kColTextDim);

        int hx = x + 28;
        const int hy = y + h - 42;
        hx += DrawHint(c, hx, hy, "A", replacing ? "Reinstall" : "Continue") + 22;
        DrawHint(c, hx, hy, "B", "Cancel");
    }

    void DrawSavesPanel(Canvas& c) {
        const GameEntry& game = games[filtered[selected]];
        const int w = std::min(660, ContentW() - 48);
        constexpr int h = 430;
        const int x = kContentX + (ContentW() - w) / 2;
        const int y = kContentTop + (ContentBottom() - kContentTop - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        int ty = y + 22;
        g_font.Draw(c, x + 24, ty + 20, g_font.Truncate(game.title, 24, w - 48), 24, kColText);
        ty += 38;

        int cx = x + 24;
        for (const SaveKind kind : {SaveKind::SaveData, SaveKind::ExtData}) {
            const bool active = kind == saves_kind;
            const bool usable = kind == SaveKind::SaveData || saves_extdata_id != 0;
            const char* label = SaveKindName(kind);
            const int chip_w = g_font.Measure(label, 18) + 28;
            c.FillRoundRect(cx, ty, chip_w, 30, 15, active ? kColAccent : kColBadge);
            g_font.Draw(c, cx + 14, CenterBaseline(ty, 30, 18), label, 18,
                        active ? kColOnAccent : (usable ? kColText : kColTextDim));
            cx += chip_w + 10;
        }
        if (saves_extdata_id == 0) {
            g_font.Draw(c, cx + 6, CenterBaseline(ty, 30, 16), "none", 16, kColTextDim);
        }
        ty += 38;

        g_font.Draw(c, x + 24, ty + 16,
                    saves_present ? "Save present on the emulated card"
                                  : "Nothing on the emulated card to back up",
                    16, saves_present ? kColTextDim : kColError);
        ty += 26;
        c.FillRect(x + 24, ty, w - 48, 1, kColRail);
        ty += 10;

        const int count = static_cast<int>(saves_backups.size());
        if (count == 0) {
            g_font.Draw(c, x + 24, ty + 24, "No backups yet.", 18, kColTextDim);
            g_font.Draw(c, x + 24, ty + 50, "Press X to create one.", 18, kColTextDim);
        }
        for (int i = 0; i < std::min(count - saves_scroll, kSavesRows); ++i) {
            const SaveBackup& backup = saves_backups[saves_scroll + i];
            const int row_y = ty + i * kSavesRowH;
            const bool selected_row = saves_scroll + i == saves_sel;
            if (selected_row) {
                c.FillRoundRect(x + 20, row_y, w - 52, kSavesRowH - 4, 8, kColSurfaceHi);
            }
            const std::string detail = FormatSize(backup.size) + "  " +
                                       std::to_string(backup.files) +
                                       (backup.files == 1 ? " file" : " files");
            const int detail_w = g_font.Measure(detail, 16);
            g_font.Draw(c, x + 30, CenterBaseline(row_y, kSavesRowH - 4, 18),
                        g_font.Truncate(backup.name, 18, w - 96 - detail_w), 18,
                        selected_row ? kColText : kColTextDim);
            g_font.Draw(c, x + w - 40 - detail_w, CenterBaseline(row_y, kSavesRowH - 4, 16), detail,
                        16, kColTextDim);
        }
        DrawListScrollbar(c, x + w - 20, ty, kSavesRows, kSavesRowH, count, saves_scroll);

        int hx = x + 24;
        const int hy = y + h - 38;
        if (count > 0) {
            hx += DrawHint(c, hx, hy, "A", "Restore") + 18;
        }
        hx += DrawHint(c, hx, hy, "X", "Back up") + 18;
        if (count > 0) {
            hx += DrawHint(c, hx, hy, "Y", "Delete") + 18;
        }
        if (saves_extdata_id != 0) {
            hx += DrawHint(c, hx, hy, "<>", "Kind") + 18;
        }
        DrawHint(c, hx, hy, "B", "Close");
    }

    void Draw() {
        Canvas& c = canvas;
        if (!ShelfMode()) {
            // The shelf's backdrop covers the whole screen itself: clearing it first only
            // cost a full-screen fill a frame.
            c.Clear(kColBg);
            DrawHintBar(c);
        }
        if (PerGameOpen()) {
            DrawDrawerPanel(c, false);
            DrawSettingsPage(c);
            DrawNotice(c);
            return;
        }
        if (!ShelfMode()) {
            DrawDrawerPanel(c, focus == Focus::Rail);
        }
        if (tab == Tab::Library) {
            DrawLibrary(c);
        } else if (tab == Tab::Install) {
            DrawInstallPage(c);
        } else if (tab == Tab::Settings) {
            DrawSettingsPage(c);
        } else if (tab == Tab::Paths) {
            DrawPathsPage(c);
        } else {
            DrawArticPage(c);
        }
        DrawNotice(c);
        if (details_open && !filtered.empty()) {
            DrawTitleDetails(c, games[filtered[selected]], details);
        }
        if (saves_open && !filtered.empty()) {
            DrawSavesPanel(c);
        }
        if (layout_picker_open) {
            DrawLayoutPicker(c);
        }
        if (preset_picker_open) {
            DrawPresetPicker(c);
        }
        if (country_picker_open) {
            DrawCountryPicker(c);
        }
        if (remap_open) {
            DrawRemapPage(c);
        }
        if (confirm) {
            DrawConfirm(c);
        }
        if (link_open) {
            DrawLink(c);
        }
        if (install_active) {
            DrawInstallProgress(c);
        }
        if (UpdateModalOpen()) {
            DrawUpdateCheckProgress(c);
        }
        if (update_download_active) {
            DrawUpdateProgress(c);
        }
        if (update_installed) {
            DrawUpdateInstalled(c);
        }
        if (info_card) {
            DrawInfoCard(c);
        }
        if (info_sheet_open) {
            DrawSettingInfo(c);
        }
        // Over whatever was pressed, dialogs included.
        DrawPressed(c);
    }

    void DrawInstallPage(Canvas& c) {
        const std::size_t count_cias = install_cias.size();
        DrawHeader(c, std::to_string(count_cias) + (count_cias == 1 ? " CIA" : " CIAs"));
        const bool content_focus = focus == Focus::Content;
        const int x = kContentX + 24;
        const int w = ContentW() - 48;
        g_font.Draw(c, x, kContentTop + 26,
                    install_dir.empty() ? std::string{"Mounted devices"}
                                        : g_font.TruncateFront(install_dir, 18, w),
                    18, kColAccent);
        c.FillRect(x, kContentTop + kInstallHeaderH, w, 1, kColRail);

        const int count = InstallRowCount();
        if (count == 0) {
            g_font.Draw(c, x + 20, kInstallTop + 30, "No CIAs or subfolders here", 20, kColTextDim);
        }
        const int base = InstallParentRows();
        for (int i = install_scroll; i < std::min(count, install_scroll + InstallRows()); ++i) {
            const int y = kInstallTop + (i - install_scroll) * kInstallRowH;
            if (i == install_sel) {
                c.FillRoundRect(x, y, w, kInstallRowH - 4, 8,
                                content_focus ? kColSurfaceHi : kColSurface);
                c.FillRoundRect(x, y + 8, 4, kInstallRowH - 20, 2,
                                content_focus ? kColAccent : kColBadge);
            }
            const int text_y = CenterBaseline(y, kInstallRowH - 4, 18);
            if (base == 1 && i == 0) {
                g_font.Draw(c, x + 20, text_y, "..", 18, kColTextDim);
                continue;
            }
            const int di = i - base;
            if (di < static_cast<int>(install_dirs.size())) {
                g_font.Draw(c, x + 20, text_y,
                            g_font.Truncate(install_dirs[di].name + "/", 18, w - 44), 18, kColText);
                continue;
            }
            DrawCiaRow(c, install_cias[di - static_cast<int>(install_dirs.size())], x, y, w);
        }
        DrawListScrollbar(c, g_screen_w - 10, kInstallTop, InstallRows(), kInstallRowH, count,
                          install_scroll);

        if (focus == Focus::Rail) {
            DrawRailHints(c);
            return;
        }
        int hx = HintX();
        const int hy = ContentBottom() + (kHintH - 26) / 2;
        hx += DrawHint(c, hx, hy, "A", SelectedCia() ? "Install" : "Open") + 22;
        hx += DrawHint(c, hx, hy, "B", "Menu") + 22;
        hx += DrawHint(c, hx, hy, "Y", "Refresh") + 22;
        DrawHint(c, hx, hy, "+ -", "Exit");
    }

    // Name on the left, then size, version and a kind badge packed to the right.
    void DrawCiaRow(Canvas& c, const CiaEntry& cia, int x, int y, int w) {
        const int text_y = CenterBaseline(y, kInstallRowH - 4, 18);
        const int badge_y = y + (kInstallRowH - 4 - 20) / 2;
        const int badge_text_y = CenterBaseline(badge_y, 20, 14);
        int right = x + w - 20;

        const char* badge = cia.readable ? TitleKindName(cia.kind) : "UNREADABLE";
        const u32 badge_col = cia.readable ? KindBadgeColor(cia.kind) : kColError;
        const int bw = g_font.Measure(badge, 14) + 14;
        right -= bw;
        c.FillRoundRect(right, badge_y, bw, 20, 7, badge_col);
        g_font.Draw(c, right + 7, badge_text_y, badge, 14, kColText);
        right -= 12;

        if (cia.readable) {
            const std::string version = FormatTitleVersion(cia.version);
            const int vw = g_font.Measure(version, 16);
            right -= vw;
            g_font.Draw(c, right, text_y, version, 16, kColTextDim);
            right -= 12;
        }

        const std::string size = FormatSize(cia.size);
        const int sw = g_font.Measure(size, 16);
        right -= sw;
        g_font.Draw(c, right, text_y, size, 16, kColTextDim);

        g_font.Draw(c, x + 20, text_y, g_font.Truncate(cia.name, 18, std::max(60, right - x - 32)),
                    18, kColText);
    }

    void DrawConfirmInstall(Canvas& c, const CiaEntry& cia, bool replacing, u16 installed_version) {
        const int w = std::min(620, g_screen_w - 48);
        constexpr int h = 268;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        int ty = y + 20;
        g_font.Draw(c, x + 24, ty + 22, "Install this title?", 24, kColText);
        ty += 36;
        g_font.Draw(c, x + 24, ty + 18, g_font.Truncate(cia.name, 18, w - 48), 18, kColTextDim);
        ty += 32;
        c.FillRect(x + 24, ty, w - 48, 1, kColRail);
        ty += 10;

        const auto row = [&](const char* label, const std::string& value, u32 color) {
            g_font.Draw(c, x + 24, ty + 18, label, 18, kColTextDim);
            g_font.Draw(c, x + 190, ty + 18, g_font.Truncate(value, 18, w - 214), 18, color);
            ty += 28;
        };
        row("Type", TitleKindName(cia.kind), kColText);
        row("Title ID", FormatTitleId(cia.program_id), kColText);
        row("Version", FormatTitleVersion(cia.version), kColText);
        if (replacing) {
            row("Replaces", FormatTitleVersion(installed_version), kColError);
        }

        int hx = x + 24;
        const int hy = y + h - 38;
        hx += DrawHint(c, hx, hy, "A", "Install") + 22;
        DrawHint(c, hx, hy, "B", "Cancel");
    }

    void DrawInstallProgress(Canvas& c) {
        const std::size_t written = install_written.load();
        const std::size_t total = install_total.load();
        const int w = std::min(560, g_screen_w - 48);
        constexpr int h = 136;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);
        g_font.Draw(c, x + 24, y + 42, g_font.Truncate("Installing " + install_name, 20, w - 48),
                    20, kColText);

        const int bar_x = x + 24;
        const int bar_y = y + 64;
        const int bar_w = w - 48;
        c.FillRoundRect(bar_x, bar_y, bar_w, 10, 5, kColRail);
        const int fill =
            total == 0 ? 0 : static_cast<int>(static_cast<u64>(bar_w) * written / total);
        c.FillRoundRect(bar_x, bar_y, std::clamp(fill, 0, bar_w), 10, 5, kColAccent);

        g_font.Draw(c, bar_x, bar_y + 36, FormatSize(written) + " / " + FormatSize(total), 18,
                    kColTextDim);
        const char* warn = "Don't close Toronja or turn off the console";
        g_font.Draw(c, x + w - 24 - g_font.Measure(warn, 18), bar_y + 36, warn, 18, kColTextDim);
    }

    void DrawUpdateCheckProgress(Canvas& c) {
        const int w = std::min(560, g_screen_w - 48);
        constexpr int h = 112;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);
        g_font.Draw(c, x + 24, y + 46,
                    update_check_kind == UpdateCheckKind::Notes
                        ? "Fetching the release notes from GitHub..."
                        : "Checking GitHub for updates...",
                    22, kColText);
        g_font.Draw(c, x + 24, y + 80, "This normally takes only a few seconds.", 18,
                    kColTextDim);
    }

    void DrawUpdateProgress(Canvas& c) {
        const std::uint64_t downloaded = update_downloaded.load();
        const std::uint64_t total = update_total.load();
        const int w = std::min(600, g_screen_w - 48);
        constexpr int h = 150;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);
        g_font.Draw(c, x + 24, y + 42,
                    g_font.Truncate("Downloading Toronja " + update_release.tag, 20, w - 48), 20,
                    kColText);

        const int bar_x = x + 24;
        const int bar_y = y + 66;
        const int bar_w = w - 48;
        c.FillRoundRect(bar_x, bar_y, bar_w, 10, 5, kColRail);
        const int fill = total == 0
                             ? 0
                             : static_cast<int>(static_cast<std::uint64_t>(bar_w) * downloaded /
                                                total);
        c.FillRoundRect(bar_x, bar_y, std::clamp(fill, 0, bar_w), 10, 5, kColAccent);
        g_font.Draw(c, bar_x, bar_y + 38,
                    FormatSize(static_cast<std::size_t>(downloaded)) + " / " +
                        FormatSize(static_cast<std::size_t>(total)),
                    18, kColTextDim);
        g_font.Draw(c, bar_x, bar_y + 66, "Verifying before updating", 16,
                    kColTextDim);
    }

    void DrawUpdateInstalled(Canvas& c) {
        const int w = std::min(640, g_screen_w - 48);
        constexpr int h = 218;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);
        g_font.Draw(c, x + 24, y + 46, "Update installed", 24, kColText);
        g_font.Draw(c, x + 24, y + 84, "Toronja " + update_release.tag + " is ready.", 19,
                    kColAccent);
        g_font.Draw(c, x + 24, y + 116,
                    "The previous NRO remains beside it with a .backup suffix.", 17,
                    kColTextDim);
        g_font.Draw(c, x + 24, y + 144, "Toronja will close and reopen on the new version.", 17,
                    kColTextDim);
        DrawHint(c, x + 24, y + h - 42, "A", "Restart");
    }

    void DrawInfoCard(Canvas& c) {
        const int w = InfoCardW();
        const int h = InfoCardH();
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        const InfoPage& page = info_card->pages[info_card->page];
        g_font.Draw(c, x + 24, y + 46, g_font.Truncate(info_card->title, 24, w - 48), 24, kColText);
        if (!page.heading.empty()) {
            g_font.Draw(c, x + 24, y + 78, g_font.Truncate(page.heading, 19, w - 48), 19,
                        kColAccent);
        }
        int line_y = y + kInfoBodyTop;
        for (const std::string& line : page.lines) {
            g_font.Draw(c, x + 24, line_y, line, kInfoBodySize,
                        kColTextDim);
            line_y += kInfoLineH;
        }

        const int count = static_cast<int>(info_card->pages.size());
        if (count > 1) {
            constexpr int dot = 8;
            constexpr int gap = 8;
            int dx = x + (w - (count * dot + (count - 1) * gap)) / 2;
            const int dy = y + h - 58;
            for (int i = 0; i < count; ++i) {
                c.FillRoundRect(dx, dy, dot, dot, dot / 2,
                                i == info_card->page ? kColAccent : kColBadge);
                dx += dot + gap;
            }
        }

        int hx = x + 24;
        const int hy = y + h - 38;
        if (count > 1) {
            hx += DrawHint(c, hx, hy, "L R", "Page") + 22;
        }
        DrawHint(c, hx, hy, "A", "Close");
    }

    void DrawLibrary(Canvas& c) {
        if (ShelfMode()) {
            DrawShelfHome(c);
            return;
        }
        std::string sub;
        if (!search.empty()) {
            sub = "Search: " + search + "  (" + std::to_string(filtered.size()) + ")";
        } else {
            sub = std::to_string(games.size()) + (games.size() == 1 ? " game" : " games");
        }
        DrawHeader(c, sub);

        const bool content_focus = focus == Focus::Content;
        if (filtered.empty()) {
            DrawEmptyLibrary(c, paths.roms_dir);
        } else {
            const Grid grid = ComputeGrid();
            for (int i = 0; i < static_cast<int>(filtered.size()); ++i) {
                int x, y;
                if (TileRect(grid, i, x, y)) {
                    DrawTile(c, games[filtered[i]], x, y, i == selected, content_focus);
                }
            }
            DrawScrollbar(c, grid);
        }
        if (focus == Focus::Rail) {
            DrawRailHints(c);
        } else {
            int hx = HintX();
            const int hy = ContentBottom() + (kHintH - 26) / 2;
            hx += DrawHint(c, hx, hy, "A", "Launch") + 22;
            hx += DrawHint(c, hx, hy, "B", "Options") + 22;
            hx += DrawHint(c, hx, hy, "L R", "Style") + 22;
            hx += DrawHint(c, hx, hy, "X", "Search") + 22;
            hx += DrawHint(c, hx, hy, "Y", "Refresh") + 22;
            hx += DrawHint(c, hx, hy, "+", "Details") + 22;
            DrawHint(c, hx, hy, "+ -", "Exit");
        }
    }

    void DrawScrollbar(Canvas& c, const Grid& grid) {
        const int total_rows = (static_cast<int>(filtered.size()) + grid.cols - 1) / grid.cols;
        if (total_rows <= grid.visible_rows) {
            return;
        }
        const int track_h = grid.visible_rows * (kTileH + kTileGap) - kTileGap;
        const int track_x = g_screen_w - 10;
        c.FillRoundRect(track_x, grid.top, 4, track_h, 2, kColRail);
        const int thumb_h = std::max(24, track_h * grid.visible_rows / total_rows);
        const int max_scroll = total_rows - grid.visible_rows;
        const int thumb_y = grid.top + (track_h - thumb_h) * scroll_row / std::max(1, max_scroll);
        c.FillRoundRect(track_x, thumb_y, 4, thumb_h, 2, kColAccent);
    }

    static constexpr int kRowH = 41;

    // Scroll the settings window now that it has overflowed the size of the screen.
    static constexpr int kSettingsTop = kTabStripTop + kTabStripH + 12;
    static constexpr int kSettingsRowStride = kRowH + 8;
    static constexpr int kSettingsFooterH = 52;

    static int SettingsVisibleRows() {
        return std::max(1,
                        (ContentBottom() - kSettingsTop - kSettingsFooterH) / kSettingsRowStride);
    }

    // The controller-mapping modal covers most of the screen and scrolls its own list.
    static constexpr int kRemapRowH = 42;
    static constexpr int kRemapTopPad = 92;    // Room for the title.
    static constexpr int kRemapBottomPad = 56; // Room for the button hints.
    static constexpr int kRemapPanelY = 44;

    static int RemapW() {
        return std::min(860, g_screen_w - 48);
    }

    static int RemapPanelH() {
        return g_screen_h - 2 * kRemapPanelY;
    }

    static int RemapVisibleRows() {
        return std::max(1, (RemapPanelH() - kRemapTopPad - kRemapBottomPad) / kRemapRowH);
    }

    void DrawSettingsTabs(Canvas& c) {
        if (settings_search_open) {
            const std::string name = "Search: " + settings_search_query;
            const int baseline = CenterBaseline(kTabStripTop, kTabStripH, 18);
            const int w = std::min(ContentW() - 48, g_font.Measure(name, 18) + kTabPadX * 2);
            const int x = kContentX + (ContentW() - w) / 2;
            c.FillRoundRect(x, kTabStripTop, w, kTabStripH, kTabStripH / 2, kColAccent);
            g_font.Draw(c, x + kTabPadX, baseline,
                        g_font.Truncate(name, 18, w - kTabPadX * 2), 18, kColOnAccent);
            return;
        }
        const char* name = CategoryName(settings_page);
        const int baseline = CenterBaseline(kTabStripTop, kTabStripH, 26);
        const int title_w = g_font.Draw(c, kContentX + 44, baseline, name, 26, kColText);
        if (!PerGameOpen() && IsAdvancedCategory(settings_page)) {
            // A reminder that stays in view the whole time an Advanced page is open.
            const char* note = "Advanced: change only what you understand";
            const int note_w = g_font.Measure(note, 16) + 52;
            const int note_x = std::min(kContentX + 44 + title_w + 24,
                                        g_screen_w - 28 - note_w);
            c.FillRoundRect(note_x, kTabStripTop + 2, note_w, kTabStripH - 4,
                            (kTabStripH - 4) / 2, kColWarnBg);
            DrawIcon(c, Icon::Warning, note_x + 22.0f, kTabStripTop + kTabStripH / 2.0f, 17.0f,
                     kColWarnText);
            g_font.Draw(c, note_x + 40, CenterBaseline(kTabStripTop + 2, kTabStripH - 4, 16), note,
                        16, kColWarnText);
        }
    }

    void DrawSettingsPage(Canvas& c) {
        DrawHeader(c, PerGameOpen() ? g_font.Truncate(per_game_title, 20, ContentW() / 2)
                                    : std::string{});
        DrawSettingsTabs(c);

        const bool content_focus = focus == Focus::Content;
        const int count = static_cast<int>(settings_rows.size());
        const int sel = SettingsSel();
        const int scroll = SettingsScroll();
        const int x = kContentX + 24;
        const int w = ContentW() - 48;
        const int last = std::min(count, scroll + SettingsVisibleRows());
        for (int i = scroll; i < last; ++i) {
            const SettingsRow& row = settings_rows[i];
            const int y = kSettingsTop + (i - scroll) * kSettingsRowStride;
            if (row.is_header) {
                const int baseline = CenterBaseline(y, kRowH, 17);
                const int label_w = g_font.Measure(row.label, 17);
                g_font.Draw(c, x + 20, baseline, row.label, 17, kColAccent);
                const int rule_x = x + 20 + label_w + 12;
                c.FillRect(rule_x, y + kRowH / 2 - 1, std::max(0, x + w - 24 - rule_x), 1,
                           kColRail);
                continue;
            }
            const bool on = i == sel;
            c.FillRect(x + 12, y + kRowH + 3, w - 24, 1, kColLine);
            if (on && content_focus) {
                DrawFocusRing(c, x, y, w, kRowH, 6, UiTime(), kColSurfaceHi);
            } else if (on) {
                c.FillRoundRect(x, y, w, kRowH, 6, kColSurface);
            }
            g_font.Draw(c, x + 20, CenterBaseline(y, kRowH, 22), row.label, 22, kColText);
            const bool overridden = row.using_global && !row.using_global();
            const int value_inset = PerGameOpen() ? 40 : 24;
            const std::string value = row.value();
            const int max_value_w = w - 20 - value_inset - g_font.Measure(row.label, 22);
            const std::string shown = g_font.Truncate(value, 22, std::max(60, max_value_w));
            const int vw = g_font.Measure(shown, 22);
            const u32 value_color = on && content_focus ? kColAccent
                                    : overridden        ? kColText
                                                        : kColTextDim;
            g_font.Draw(c, x + w - value_inset - vw, CenterBaseline(y, kRowH, 22), shown, 22,
                        value_color);
            if (overridden) {
                c.FillRoundRect(x + w - 26, y + kRowH / 2 - 5, 10, 10, 5, kColAccent);
            }
        }
        DrawListScrollbar(c, g_screen_w - 20, kSettingsTop, SettingsVisibleRows(),
                          kSettingsRowStride, count, scroll);

        const int footer_y = ContentBottom() - kSettingsFooterH;
        const bool has_sel = sel >= 0 && sel < count && !settings_rows[sel].is_header;
        const std::string description = has_sel ? settings_rows[sel].description : std::string{};
        g_font.Draw(c, x + 20, footer_y + 16, g_font.Truncate(description, 18, w - 40), 18,
                    kColText);
        std::string note =
            has_sel && settings_rows[sel].needs_restart
                ? std::string{"Takes effect the next time you launch a game."}
                : std::string{"Graphics backend: "} + ActiveGraphicsBackendName();
        if (PerGameOpen()) {
            const bool overridden =
                has_sel && settings_rows[sel].using_global && !settings_rows[sel].using_global();
            note = overridden ? "Set for this game only." : "Following the global setting.";
        }
        g_font.Draw(c, x + 20, footer_y + 42, note, 18, kColTextDim);

        if (focus == Focus::Rail) {
            DrawRailHints(c);
        } else {
            int hx = HintX();
            const int hy = ContentBottom() + (kHintH - 26) / 2;
            const bool modal = has_sel && settings_rows[sel].modal != SettingsModal::None;
            if (modal) {
                hx += DrawHint(c, hx, hy, "A", "Configure") + 22;
            } else if (has_sel && settings_rows[sel].boolean) {
                hx += DrawHint(c, hx, hy, "A", "Toggle") + 22;
            } else {
                hx += DrawHint(c, hx, hy, "<>", "Change") + 22;
            }
            if (PerGameOpen() && has_sel && settings_rows[sel].set_global) {
                hx += DrawHint(c, hx, hy, "X",
                               settings_rows[sel].using_global() ? "Override" : "Use Global") + 22;
            }
            if (!PerGameOpen()) {
                hx += DrawHint(c, hx, hy, "X", "Info") + 22;
            }
            hx += DrawHint(c, hx, hy, "Y", "Search") + 22;
            if (!settings_search_open) {
                hx += DrawHint(c, hx, hy, "L R", "Page") + 22;
            }
            hx += DrawHint(c, hx, hy, "B",
                           settings_search_open ? "Back" : PerGameOpen() ? "Done" : "Menu") + 22;
            DrawHint(c, hx, hy, "+ -", "Exit");
        }
    }

    void DrawConfirm(Canvas& c) {
        const int body = 86 + 26 * static_cast<int>(confirm->lines.size());
        const int note_y = confirm->note.empty() ? body : body + 8;
        const int hint_y = note_y + (confirm->note.empty() ? 4 : 30);
        const int h = hint_y + 38;
        const int w = std::min(620, g_screen_w - 48);
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        g_font.Draw(c, x + 24, y + 46, confirm->title, 24, kColText);
        int line_y = y + 86;
        for (const std::string& line : confirm->lines) {
            g_font.Draw(c, x + 24, line_y, line, 18, kColTextDim);
            line_y += 26;
        }
        if (!confirm->note.empty()) {
            g_font.Draw(c, x + 24, y + note_y, confirm->note, 18, kColAccent);
        }

        int hx = x + 24;
        const int hy = y + hint_y;
        // The two hints double as touch buttons (with room round them for a finger).
        const int accept_w = DrawHint(c, hx, hy, "A", confirm->accept);
        confirm_accept_rect = {hx - 12, hy - 14, accept_w + 24, 54};
        hx += accept_w + 22;
        const int cancel_w =
            DrawHint(c, hx, hy, "B", confirm->cancel_label ? confirm->cancel_label : "Cancel");
        confirm_cancel_rect = {hx - 10, hy - 14, cancel_w + 24, 54};
    }

    // A centred modal to choose which bundle of settings the reset row applies.
    void DrawPresetPicker(Canvas& c) {
        const int w = std::min(620, g_screen_w - 48);
        constexpr int row_h = 58;
        constexpr int top_pad = 78;    // Room for the title and subtitle.
        constexpr int bottom_pad = 82; // Room for the disclaimer and the button hints.
        const int h = top_pad + NumSettingsPresets * row_h + bottom_pad;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        g_font.Draw(c, x + 24, y + 40, "Reset All Settings", 24, kColText);
        g_font.Draw(c, x + 24, y + 64, "Choose the settings to reset to", 16, kColTextDim);

        for (int i = 0; i < NumSettingsPresets; ++i) {
            const int ry = y + top_pad + i * row_h;
            const int rx = x + 16;
            const int rw = w - 32;
            if (i == preset_sel) {
                c.FillRoundRect(rx, ry, rw, row_h - 4, 8, kColSurfaceHi);
                c.FillRoundRect(rx, ry + 8, 4, row_h - 20, 2, kColAccent);
            }
            const auto preset = SettingsPresetAt(i);
            g_font.Draw(c, rx + 20, ry + 24, SettingsPresetName(preset), 20, kColText);
            g_font.Draw(c, rx + 20, ry + 46, SettingsPresetSummary(preset), 16, kColTextDim);
        }

        int hx = x + 24;
        const int hy = y + h - 38;
        hx += DrawHint(c, hx, hy, "A", "Choose") + 22;
        DrawHint(c, hx, hy, "B", "Cancel");
    }

    // A centred modal to choose the profile's country from the console's full list.
    void DrawCountryPicker(Canvas& c) {
        const std::vector<CountryOption>& options = CountryOptions();
        const int count = static_cast<int>(options.size());
        const int w = std::min(620, g_screen_w - 48);
        constexpr int top_pad = 78;    // Room for the title and subtitle.
        constexpr int bottom_pad = 56; // Room for the button hints.
        const int h = top_pad + kCountryRows * kCountryRowH + bottom_pad;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        g_font.Draw(c, x + 24, y + 40, "Country", 24, kColText);
        g_font.Draw(c, x + 24, y + 64, "Where the console reports it is being used", 16,
                    kColTextDim);

        const int selected_code = GetProfileCountry();
        for (int i = country_scroll; i < std::min(count, country_scroll + kCountryRows); ++i) {
            const int ry = y + top_pad + (i - country_scroll) * kCountryRowH;
            const int rx = x + 16;
            const int rw = w - 32;
            if (i == country_sel) {
                c.FillRoundRect(rx, ry, rw, kCountryRowH - 4, 8, kColSurfaceHi);
                c.FillRoundRect(rx, ry + 8, 4, kCountryRowH - 20, 2, kColAccent);
            }
            const bool current = options[i].code == selected_code;
            g_font.Draw(c, rx + 20, CenterBaseline(ry, kCountryRowH - 4, 20),
                        g_font.Truncate(options[i].name, 20, rw - 140), 20,
                        current ? kColAccent : kColText);
            // Countries outside the configured region are still selectable, just flagged.
            if (!IsCountryValidForRegion(options[i].code)) {
                const char* note = "wrong region";
                g_font.Draw(c, rx + rw - 24 - g_font.Measure(note, 16),
                            CenterBaseline(ry, kCountryRowH - 4, 16), note, 16, kColTextDim);
            }
        }
        DrawListScrollbar(c, x + w - 8, y + top_pad, kCountryRows, kCountryRowH, count,
                          country_scroll);

        int hx = x + 24;
        const int hy = y + h - 38;
        hx += DrawHint(c, hx, hy, "A", "Choose") + 22;
        hx += DrawHint(c, hx, hy, "L R", "Page") + 22;
        DrawHint(c, hx, hy, "B", "Cancel");
    }

    // A centred modal to choose which layouts R3 cycles through in-game.
    void DrawLayoutPicker(Canvas& c) {
        const int count = GetScreenLayoutCount();
        const int w = std::min(620, g_screen_w - 48);
        constexpr int row_h = 44;
        constexpr int top_pad = 78;    // Room for the title and subtitle.
        constexpr int bottom_pad = 56; // Room for the button hints.
        const int h = top_pad + count * row_h + bottom_pad;
        const int x = (g_screen_w - w) / 2;
        const int y = (g_screen_h - h) / 2;
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        g_font.Draw(c, x + 24, y + 40, "R3 Screen Layouts", 24, kColText);
        g_font.Draw(c, x + 24, y + 64, "Choose which layouts R3 cycles through in-game", 16,
                    kColTextDim);

        for (int i = 0; i < count; ++i) {
            const int ry = y + top_pad + i * row_h;
            const int rx = x + 16;
            const int rw = w - 32;
            if (i == layout_picker_sel) {
                c.FillRoundRect(rx, ry, rw, row_h - 4, 8, kColSurfaceHi);
                c.FillRoundRect(rx, ry + 8, 4, row_h - 20, 2, kColAccent);
            }
            const bool enabled = (GetLayoutCycleMask() & (1u << i)) != 0;
            g_font.Draw(c, rx + 20, CenterBaseline(ry, row_h - 4, 20), GetScreenLayoutName(i), 20,
                        kColText);
            const char* state = enabled ? "On" : "Off";
            const int sw = g_font.Measure(state, 20);
            g_font.Draw(c, rx + rw - 24 - sw, CenterBaseline(ry, row_h - 4, 20), state, 20,
                        enabled ? kColAccent : kColTextDim);
        }

        int hx = x + 24;
        const int hy = y + h - 38;
        hx += DrawHint(c, hx, hy, "A", "Toggle") + 22;
        DrawHint(c, hx, hy, "B", "Done");
    }

    // A near-fullscreen modal that allows rebinding inputs.
    void DrawRemapPage(Canvas& c) {
        const int x = (g_screen_w - RemapW()) / 2;
        const int y = kRemapPanelY;
        const int w = RemapW();
        const int h = RemapPanelH();
        c.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xC0));
        c.RoundBorder(x, y, w, h, 14, 2, kColBadge, kColSurface);

        g_font.Draw(c, x + 24, y + 40, "Controller Mapping", 24, kColText);
        g_font.Draw(c, x + 24, y + 66,
                    "Controller changes apply the next time you launch a game.",
                    16, kColTextDim);

        const int list_top = y + kRemapTopPad;
        const int rx = x + 16;
        const int rw = w - 32;
        const int last = std::min(NumMappableControls, remap_scroll + RemapVisibleRows());
        for (int i = remap_scroll; i < last; ++i) {
            const int ry = list_top + (i - remap_scroll) * kRemapRowH;
            const bool on = i == remap_sel;
            if (on) {
                c.FillRoundRect(rx, ry, rw, kRemapRowH - 4, 8, kColSurfaceHi);
                c.FillRoundRect(rx, ry + 8, 4, kRemapRowH - 20, 2, kColAccent);
            }
            const auto control = static_cast<MappableControl>(i);
            g_font.Draw(c, rx + 20, CenterBaseline(ry, kRemapRowH - 4, 20), ControlName(control), 20,
                        kColText);
            const char* value = PhysicalButtonName(GetMapping(control));
            const int vw = g_font.Measure(value, 20);
            g_font.Draw(c, rx + rw - 24 - vw, CenterBaseline(ry, kRemapRowH - 4, 20), value, 20,
                        on ? kColAccent : kColTextDim);
        }
        DrawListScrollbar(c, x + w - 12, list_top, RemapVisibleRows(), kRemapRowH,
                          NumMappableControls, remap_scroll);

        int hx = x + 24;
        const int hy = y + h - 38;
        hx += DrawHint(c, hx, hy, "<>", "Change") + 22;
        hx += DrawHint(c, hx, hy, "A", "Next") + 22;
        hx += DrawHint(c, hx, hy, "X", "Unbind") + 22;
        hx += DrawHint(c, hx, hy, "Y", "Default") + 22;
        DrawHint(c, hx, hy, "B", "Back");
    }

    void DrawHintBar(Canvas& c) {
        c.FillRect(0, ContentBottom(), g_screen_w, kHintH, kColHintBar);
        c.FillRect(0, ContentBottom(), g_screen_w, 1, kColRail);
    }

    // Legend shown while the cursor sits on the Library/Settings rail.
    void DrawRailHints(Canvas& c) {
        int hx = HintX();
        const int hy = ContentBottom() + (kHintH - 26) / 2;
        hx += DrawHint(c, hx, hy, "^v", "Move") + 22;
        hx += DrawHint(c, hx, hy, "A", "Open") + 22;
        hx += DrawHint(c, hx, hy, "B", "Back") + 22;
        DrawHint(c, hx, hy, "+ -", "Exit");
    }

    // Full-frame busy indicator for the brief blocking scans.
    void ShowBusy(std::string_view msg) {
        Draw();
        canvas.FillRect(0, 0, g_screen_w, g_screen_h, MakeColor(0x10, 0x11, 0x13, 0xB0));
        const int tw = g_font.Measure(msg, 22);
        const int w = tw + 56, h = 56;
        const int x = (g_screen_w - w) / 2, y = (g_screen_h - h) / 2;
        canvas.FillRoundRect(x, y, w, h, 12, kColSurfaceHi);
        g_font.Draw(canvas, x + 28, CenterBaseline(y, h, 22), msg, 22, kColText);
        Present();
    }

    void EnsureFramebuffer() {
        if (fb_ready) {
            return;
        }
        framebufferCreate(&fb, nwindowGetDefault(), kPanelW, kPanelH, PIXEL_FORMAT_RGBA_8888, 2);
        framebufferMakeLinear(&fb);
        fb_ready = true;
    }

    // Picks up a rotation changed from the Settings tab and resizes the canvas to match.
    void ApplyRotation() {
        const int rotation = GetMenuRotation();
        if (rotation == g_rotation && canvas.Width() == g_screen_w) {
            return;
        }
        g_rotation = rotation;
        g_screen_w = RotatedUpright() ? kPanelH : kPanelW;
        g_screen_h = RotatedUpright() ? kPanelW : kPanelH;
        canvas.Resize(g_screen_w, g_screen_h);
        ScrollSelectionsIntoView();
    }

    void ScrollSelectionsIntoView() {
        EnsureVisible(ComputeGrid());
        ScrollSettingsIntoView();
        ScrollRemapIntoView();
    }

    void DrawLoading() {
        canvas.Clear(kColBg);
        const char* msg = "Loading library...";
        const int w = g_font.Measure(msg, 24);
        g_font.Draw(canvas, kContentX + (ContentW() - w) / 2, g_screen_h / 2, msg, 24, kColTextDim);
    }

    // Turns the canvas back onto the panel.
    void Present() {
        EnsureFramebuffer();
        u32 pitch = 0;
        auto* base = static_cast<u8*>(framebufferBegin(&fb, &pitch));
        auto* dst = reinterpret_cast<u32*>(base);
        const int stride = static_cast<int>(pitch / sizeof(u32));
        const u32* src = canvas.Data();
        const int cw = canvas.Width();
        const int ch = canvas.Height();
        constexpr int kTile = 32;
        switch (g_rotation) {
        case 90:
            for (int y0 = 0; y0 < ch; y0 += kTile) {
                for (int x0 = 0; x0 < cw; x0 += kTile) {
                    for (int y = y0, ymax = std::min(y0 + kTile, ch); y < ymax; ++y) {
                        for (int x = x0, xmax = std::min(x0 + kTile, cw); x < xmax; ++x) {
                            dst[x * stride + (ch - 1 - y)] = src[y * cw + x];
                        }
                    }
                }
            }
            break;
        case 180:
            for (int y = 0; y < ch; ++y) {
                u32* row = dst + (ch - 1 - y) * stride;
                for (int x = 0; x < cw; ++x) {
                    row[cw - 1 - x] = src[y * cw + x];
                }
            }
            break;
        case 270:
            for (int y0 = 0; y0 < ch; y0 += kTile) {
                for (int x0 = 0; x0 < cw; x0 += kTile) {
                    for (int y = y0, ymax = std::min(y0 + kTile, ch); y < ymax; ++y) {
                        for (int x = x0, xmax = std::min(x0 + kTile, cw); x < xmax; ++x) {
                            dst[(cw - 1 - x) * stride + y] = src[y * cw + x];
                        }
                    }
                }
            }
            break;
        default:
            for (int y = 0; y < ch; ++y) {
                std::memcpy(dst + y * stride, src + y * cw, static_cast<std::size_t>(cw) * 4);
            }
            break;
        }
        framebufferEnd(&fb);
    }

    Canvas canvas;
    bool touch_was_down = false;
    // Set by a second touch on the focused tile so Run() can escape the loop.
    std::optional<std::string> pending_launch;
};

} // namespace

MenuResult RunMenu(PadState& pad) {
    if (!InitMenuFont()) {
        // Exit on no font found.
        return {MenuAction::Exit, {}};
    }
    // The last game may have written to the CFG savegame the System page reads.
    RefreshSystemSettings();
    Menu menu;
    return menu.Run(pad);
}

void SetMenuNotice(const std::string& text, bool error) {
    ShowNotice(text, error);
}

void ShutdownMenu() {
    ShutdownMenuFont();
}

Ui::Font* GetMenuFont() {
    return InitMenuFont() ? &g_font : nullptr;
}

} // namespace SwitchFrontend
