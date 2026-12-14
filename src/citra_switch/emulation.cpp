// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <new>
#include <string>
#include <optional>
#include <thread>
#include <fmt/format.h>

#include "citra_switch/applets/swkbd.h"
#include "citra_switch/config.h"
#include "citra_switch/emu_window.h"
#include "citra_switch/game_share.h"
#include "citra_switch/overlay_menu.h"
#include "common/file_util.h"
#include "common/horizon_boost.h"
#include "common/horizon_meminfo.h"
#include "common/horizon_thread.h"
#include "common/thread.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/applets/default_applets.h"
#include "core/loader/loader.h"
#include "core/movie.h"
#include "core/perf_stats.h"
#include "core/savestate.h"
#include "video_core/gpu.h"
#include "video_core/overlay.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "video_core/shader_precompile.h"

#if defined(__SWITCH2__)
extern "C" void DekoponBootMark(const char* stage);
#define EXIT_MARK(stage) DekoponBootMark(stage)
#else
#define EXIT_MARK(stage) ((void)0)
#endif

namespace SwitchFrontend {

namespace {

std::thread s_emu_thread;
std::atomic<bool> s_stop{true};
// Set true once system.Load succeeds.
// This lets the menu tell a crash/bad ROM apart from a clean exit.
std::atomic<bool> s_load_ok{false};
std::atomic<bool> s_artic_disconnected{false};
// Set when the game could not be given its memory (the 3DS's RAM is allocated at load).
std::atomic<bool> s_out_of_memory{false};
// Freezes the guest between run loop slices.
std::atomic<bool> s_paused{false};
// Layout requests originate on the frontend thread and are consumed by the sole GPU producer.
std::atomic<bool> s_layout_update_pending{false};
std::atomic<bool> s_movie_throttle_enabled{false};
std::atomic<std::int32_t> s_movie_throttle_clock_percentage{45};
std::atomic<bool> s_movie_playback_detected{false};
std::atomic<bool> s_movie_throttle_active{false};

// How long the paused loop waits between repaints.
constexpr auto kPausedFrameInterval = std::chrono::milliseconds(8);
constexpr std::int32_t kMovieThrottleClockMin = 10;
constexpr std::int32_t kMovieThrottleClockMax = 100;

void ApplyMovieCpuThrottle(Core::System& system) {
    if (!s_movie_throttle_enabled.load(std::memory_order_relaxed) || !system.IsPoweredOn()) {
        return;
    }
    const u32 percentage =
        static_cast<u32>(s_movie_throttle_clock_percentage.load(std::memory_order_relaxed));
    system.CoreTiming().UpdateClockSpeed(percentage);
    if (!s_movie_throttle_active.exchange(true, std::memory_order_relaxed)) {
        LOG_INFO(Frontend, "Experimental movie CPU throttle enabled at {}%", percentage);
    }
}

void RestoreMovieCpuClock(Core::System& system) {
    if (!s_movie_throttle_active.exchange(false, std::memory_order_relaxed) ||
        !system.IsPoweredOn()) {
        return;
    }
    const u32 percentage = Settings::values.cpu_clock_percentage.GetValue();
    system.CoreTiming().UpdateClockSpeed(percentage);
    LOG_INFO(Frontend, "Experimental movie CPU throttle ended. CPU clock restored to {}%",
             percentage);
}

void RegisterMovieCpuThrottle(Core::System& system) {
    s_movie_playback_detected = false;
    s_movie_throttle_active = false;
    system.RegisterMoviePlaybackStateChanged([&system](bool playing) {
        s_movie_playback_detected.store(playing, std::memory_order_relaxed);
        if (playing) {
            ApplyMovieCpuThrottle(system);
        } else {
            RestoreMovieCpuClock(system);
        }
    });
}

// The screen arrangements R3 cycles through.
struct ScreenLayoutPreset {
    Settings::LayoutOption layout;
    bool swap_screen;
    bool upright_screen;
    bool upright_flipped;
    Settings::SmallScreenPosition small_screen_position;
    const char* name;
};

constexpr std::array<ScreenLayoutPreset, 10> s_layout_presets{{
    {Settings::LayoutOption::Default, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Vertical stack"},
    {Settings::LayoutOption::SideScreen, false, false, false,
     Settings::SmallScreenPosition::MiddleRight, "Side by side"},
    {Settings::LayoutOption::LargeScreen, false, false, false,
     Settings::SmallScreenPosition::MiddleRight, "Large top, small bottom"},
    {Settings::LayoutOption::LargeScreen, true, false, false,
     Settings::SmallScreenPosition::MiddleRight, "Large bottom, small top"},
    {Settings::LayoutOption::TopScreenOnly, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Top screen only"},
    {Settings::LayoutOption::BottomScreenOnly, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Bottom screen only"},
    {Settings::LayoutOption::Default, false, true, false,
     Settings::SmallScreenPosition::BottomRight, "Vertical stack (rotate console)"},
    {Settings::LayoutOption::HybridScreen, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Hybrid screen"},
    {Settings::LayoutOption::Default, false, true, true,
     Settings::SmallScreenPosition::BottomRight, "Vertical stack (rotate console other way)"},
    {Settings::LayoutOption::OverlayScreen, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Bottom screen overlay"},
}};

// Anchors the overlaid screen can snap to.
constexpr std::array<const char*, 8> s_overlay_position_names{
    "Top right",  "Middle right", "Bottom right", "Top left",
    "Middle left", "Bottom left", "Top centre",   "Bottom centre",
};

// Step sizes for the overlaid screen's size and opacity, in percent.
constexpr int kOverlaySizeStep = 5;
constexpr int kOverlayOpacityStep = 10;

// Step size for the gap between the two screens.
constexpr int kScreenGapStep = 4;

// Kept consistent with Settings so the first press advances past the boot default.
std::size_t s_layout_index = 0;
// The layout in use when the last game was closed (or the app left): the next game
// starts in it. -1: none chosen yet, the settings decide.
int s_saved_layout = -1;

// Bitmask of presets R3 cycles through. Bit i set means preset i is in the rotation.
std::atomic<std::uint32_t> s_layout_cycle_mask{(1u << s_layout_presets.size()) - 1};

// Applies the preset at s_layout_index and requests a framebuffer relayout.
void ApplyCurrentLayout() {
    const ScreenLayoutPreset& preset = s_layout_presets[s_layout_index];
    Settings::values.layout_option = preset.layout;
    Settings::values.swap_screen = preset.swap_screen;
    Settings::values.upright_screen = preset.upright_screen;
    Settings::values.upright_screen_flipped = preset.upright_flipped;
    Settings::values.small_screen_position = preset.small_screen_position;
    s_layout_update_pending.store(true, std::memory_order_release);
    LOG_INFO(Frontend, "Screen layout: {}", preset.name);
}

// Points s_layout_index at whichever preset matches the live settings, so the name the menus
// report stays truthful after a swap lands on another preset's arrangement.
void SyncLayoutIndex() {
    const auto& v = Settings::values;
    for (std::size_t i = 0; i < s_layout_presets.size(); ++i) {
        const ScreenLayoutPreset& preset = s_layout_presets[i];
        if (preset.layout == v.layout_option.GetValue() &&
            preset.swap_screen == v.swap_screen.GetValue() &&
            preset.upright_screen == v.upright_screen.GetValue() &&
            preset.upright_flipped == v.upright_screen_flipped.GetValue() &&
            preset.small_screen_position == v.small_screen_position.GetValue()) {
            s_layout_index = i;
            return;
        }
    }
}

// Save states are keyed by the running title and, when replaying, the active movie.
bool CurrentSaveStateKey(u64& program_id, u64& movie_id) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return false;
    }
    program_id = 0;
    if (system.GetAppLoader().ReadProgramId(program_id) != Loader::ResultStatus::Success) {
        return false;
    }
    movie_id = system.Movie().GetCurrentMovieID();
    return true;
}

// Turns a completed save state request into an on-screen message.
void ReportSaveStateEvent(Core::System& system) {
    const auto event = system.TakeSaveStateEvent();
    if (!event) {
        return;
    }
    const char* verb = event->loading ? "Load" : "Save";
    if (event->success) {
        VideoCore::PostOverlayToast(
            fmt::format("{}d state {}", verb, SaveStateSlotName(event->slot)));
    } else {
        VideoCore::PostOverlayToast(fmt::format("{} failed: {}", verb, event->message), 4000);
    }
}

/// Returns true if `path` is a 3DS title.
bool IsLoadableRom(const std::string& path) {
    auto loader = Loader::GetLoader(path);
    if (!loader) {
        return false;
    }
    bool executable = false;
    return loader->IsExecutable(executable) == Loader::ResultStatus::Success && executable;
}

/// Picks a ROM to boot
std::string ResolveRomPath(const std::string& rom_arg) {
    if (!rom_arg.empty()) {
        if (IsLoadableRom(rom_arg)) {
            return rom_arg;
        }
        LOG_WARNING(Frontend, "ROM argument '{}' is not a loadable 3DS title", rom_arg);
    }

    const std::string roms_dir = FileUtil::GetUserPath(FileUtil::UserPath::UserDir) + "roms/";
    FileUtil::CreateFullPath(roms_dir);

    std::string found;
    FileUtil::ForeachDirectoryEntry(
        nullptr, roms_dir,
        [&found](u64*, const std::string& directory, const std::string& virtual_name) {
            if (!found.empty()) {
                return true;
            }
            const std::string path = directory + virtual_name;
            if (!FileUtil::IsDirectory(path) && IsLoadableRom(path)) {
                found = path;
            }
            return true;
        });
    return found;
}

// While a game starts, every log line goes to the card at once; the user's own setting
// comes back once it runs, or when the session ends without having got that far.
bool s_instant_log_forced = false;
bool s_instant_log_saved = false;

void ForceInstantLog() {
    if (!s_instant_log_forced) {
        s_instant_log_saved = Settings::values.instant_debug_log.GetValue();
        s_instant_log_forced = true;
    }
    Settings::values.instant_debug_log = true;
}

void RestoreInstantLog() {
    if (s_instant_log_forced) {
        Settings::values.instant_debug_log = s_instant_log_saved;
        s_instant_log_forced = false;
    }
}
// Holds CPU boost from boot until the initial burst of compiles dies down.
class BootBoost {
public:
    BootBoost()
        : scope{std::in_place}, start{Clock::now()}, window_start{start},
          window_base{Common::Horizon::translated_instructions.load(std::memory_order_relaxed)} {}

    void Update() {
        if (!scope) {
            return;
        }
        const auto now = Clock::now();
        if (now - window_start < Window) {
            return;
        }
        const auto total =
            Common::Horizon::translated_instructions.load(std::memory_order_relaxed);
        quiet_windows = total - window_base < QuietInstructions ? quiet_windows + 1 : 0;
        window_start = now;
        window_base = total;
        if (quiet_windows >= QuietWindows || now - start >= Limit) {
            End();
        }
    }

    void End() {
        if (!scope) {
            return;
        }
        scope.reset();
        LOG_INFO(Frontend, "Boot CPU boost ended after {} ms",
                 std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start)
                     .count());
    }

private:
    using Clock = std::chrono::steady_clock;

    static constexpr auto Window = std::chrono::milliseconds(500);
    static constexpr auto Limit = std::chrono::seconds(30);
    static constexpr std::uint64_t QuietInstructions = 5000;
    static constexpr int QuietWindows = 4;

    std::optional<Common::Horizon::CpuBoostScope> scope;
    Clock::time_point start;
    Clock::time_point window_start;
    std::uint64_t window_base{};
    int quiet_windows{};
};

void EmuThread(std::string path) {
    Common::SetCurrentThreadName("EmuThread");
    if (!Common::Horizon::PinCurrentThread(Common::Horizon::CoreEmu)) {
        LOG_WARNING(Frontend, "Failed to pin emulation thread to core 2");
    }

    auto& system = Core::System::GetInstance();
    EmuWindow_Switch* window = GetEmuWindow();
    if (!window) {
        LOG_CRITICAL(Frontend, "No EmuWindow available");
        s_stop = true;
        return;
    }

    // Mesa's Switch driver cannot reliably present renderbuffers across shared contexts
    window->MakeCurrent();

    u64 program_id = 0;
    std::optional<BootBoost> boot_boost;
    {
        const Common::Horizon::CpuBoostScope boost;

        system.EjectCartridge();
        if (!GetInsertedCartridge().empty()) {
            system.InsertCartridge(GetInsertedCartridge());
        }

        LOG_INFO(Frontend, "Heap before the game: {} MiB free, {} MiB in use",
                 Common::GetHorizonHeapFree() >> 20, Common::GetHorizonHeapInUse() >> 20);
        Core::System::ResultStatus load_result;
        try {
            load_result = system.Load(*window, path);
        } catch (const std::bad_alloc&) {
            // The 3DS's RAM alone is over 260 MiB. Started from the Album (applet mode) the
            // Switch gives a homebrew far less memory than as a game, and this is where it
            // shows: say so instead of ending in a fatal error.
            s_out_of_memory = true;
            LOG_CRITICAL(Frontend, "Not enough memory to load '{}' ({} MiB free)", path,
                         Common::GetHorizonHeapFree() >> 20);
            window->DoneCurrent();
            s_stop = true;
            return;
        }
        if (load_result != Core::System::ResultStatus::Success) {
            s_artic_disconnected =
                load_result == Core::System::ResultStatus::ErrorArticDisconnected;
            LOG_CRITICAL(Frontend, "Failed to load ROM '{}' (error {})", path,
                         static_cast<int>(load_result));
            window->DoneCurrent();
            s_stop = true;
            return;
        }

        s_load_ok = true;

        system.GetAppLoader().ReadProgramId(program_id);
        system.GPU().ApplyPerProgramSettings(program_id);

        // Load any cached disk shaders
        // Always say so on screen: with a populated cache this can take many seconds, and
        // until now it passed on a black screen. The message rides on the overlay toast,
        // which is only drawn as part of a present, so present a frame for each update.
        auto last_update = std::chrono::steady_clock::time_point{};
        system.GPU().Renderer().Rasterizer()->LoadDefaultDiskResources(
            s_stop, [&system, last_update](VideoCore::LoadCallbackStage stage,
                                           std::size_t current, std::size_t total,
                                           const std::string& name) mutable {
                if (stage == VideoCore::LoadCallbackStage::Complete) {
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now - last_update < std::chrono::milliseconds{100}) {
                    return;
                }
                last_update = now;
                std::string text = "Loading shaders";
                if (VideoCore::g_precompile_active.load(std::memory_order_relaxed)) {
                    // The wait that can be left: say how.
                    text = fmt::format("Building shaders {}/{} - B to skip", current, total);
                } else {
                    if (!name.empty()) {
                        text += ": " + name;
                    }
                    if (total > 0) {
                        text += fmt::format(" {}/{}", current, total);
                    }
                }
                VideoCore::PostOverlayToast(text, 1500);
                Core::PerfStats::game_frames_updated = true;
                system.GPU().SwapBuffers();
            });
        boot_boost.emplace();
    }

    LOG_INFO(Frontend, "Emulation started (program id {:016X})", program_id);
    RestoreInstantLog();
    GameShare::Start();
    while (!s_stop) {
        if (s_layout_update_pending.exchange(false, std::memory_order_acq_rel)) {
            system.GPU().UpdateCurrentFramebufferLayout();
            Core::PerfStats::game_frames_updated = true;
        }
        if (s_paused.load(std::memory_order_relaxed)) {
            boot_boost->End();
            // The overlay is only drawn as part of a frame present, so the last frame has to keep being presented.
            Core::PerfStats::game_frames_updated = true;
            system.GPU().SwapBuffers();
            std::this_thread::sleep_for(kPausedFrameInterval);
            continue;
        }

        const Core::System::ResultStatus result = system.RunLoop();
        GameShare::Tick(system);
        boot_boost->Update();
        ReportSaveStateEvent(system);
        if (result == Core::System::ResultStatus::Success) {
            continue;
        }
        // A rejected save or load leaves the guest untouched, so keep running.
        if (result == Core::System::ResultStatus::ErrorSavestate) {
            LOG_ERROR(Frontend, "Save state operation failed: {}", system.GetStatusDetails());
            continue;
        }
        if (result == Core::System::ResultStatus::ShutdownRequested) {
            LOG_INFO(Frontend, "Guest requested shutdown");
        } else {
            s_artic_disconnected =
                result == Core::System::ResultStatus::ErrorArticDisconnected;
            LOG_CRITICAL(Frontend, "Emulation halted: {} (error {})", system.GetStatusDetails(),
                         static_cast<int>(result));
        }
        break;
    }

    // No more screenshots are requested from here on; the renderer is about to go away.
    GameShare::Stop();

    // Closing the game: write the driver's shader cache now, while a frame can still be
    // presented, and say so. For a big game this takes several seconds, and on a black
    // screen it looks like a hang - which invites force-closing mid-write.
    {
        auto last_update = std::chrono::steady_clock::time_point{};
        system.GPU().Renderer().Rasterizer()->SaveDiskResources(
            [&system, last_update](VideoCore::LoadCallbackStage, std::size_t current,
                                   std::size_t total, const std::string&) mutable {
                const auto now = std::chrono::steady_clock::now();
                if (total > 0 && current < total &&
                    now - last_update < std::chrono::milliseconds{150}) {
                    return;
                }
                last_update = now;
                std::string text = "Saving shader cache, please wait";
                if (total > 0) {
                    text += fmt::format(" {}%", current * 100 / total);
                }
                VideoCore::PostOverlayToast(text, 3000);
                Core::PerfStats::game_frames_updated = true;
                system.GPU().SwapBuffers();
            });
    }

    // What follows (freeing the GPU's resources, mostly) can take many seconds and draws
    // nothing. The last frame presented stays on screen meanwhile: make it one that says
    // what is going on instead of a black one.
    if (system.IsPoweredOn()) {
        ShowClosingScreen();
        for (int i = 0; i < 2; ++i) {
            Core::PerfStats::game_frames_updated = true;
            system.GPU().SwapBuffers();
        }
    }

    window->DoneCurrent();
    s_stop = true;
}

} // namespace

void LogInstantlyUntilGameRuns() {
    ForceInstantLog();
}

bool ReadRomInfo(const std::string& path, u64& program_id, std::string& title) {
    auto loader = Loader::GetLoader(path);
    if (!loader) {
        return false;
    }
    program_id = 0;
    loader->ReadProgramId(program_id);
    loader->ReadTitle(title, true);
    return program_id != 0;
}

bool BootRom(const std::string& rom_arg) {
    const std::string path = ResolveRomPath(rom_arg);
    if (path.empty()) {
        LOG_CRITICAL(Frontend, "No loadable ROM found. Place a .3ds/.cci/.cxi/.3dsx in {}roms/",
                     FileUtil::GetUserPath(FileUtil::UserPath::UserDir));
        return false;
    }

    // Until the game is running every log line goes to the card at once. A start that
    // hangs has to be killed, and what was still in the log's buffer went with it: the
    // one such log we have ends in the middle of the settings dump, a second or two
    // before whatever it was waiting on.
    ForceInstantLog();
    LOG_INFO(Frontend, "Booting ROM {}", path);
    // Nothing left over from the last game's menu or its closing screen.
    VideoCore::SetOverlayMenuState({});

    VideoCore::g_precompile_on_load.store(IsShaderPrecompileEnabled(),
                                          std::memory_order_relaxed);
    VideoCore::g_precompile_skip.store(false, std::memory_order_relaxed);
    s_load_ok = false;
    s_artic_disconnected = false;
    s_out_of_memory = false;
    s_paused = false;
    auto& system = Core::System::GetInstance();
    FileUtil::SetCurrentRomPath(path);

    // Register the loader early so the core reuses it during Load.
    auto app_loader = Loader::GetLoader(path);
    if (app_loader) {
        system.RegisterAppLoaderEarly(app_loader);
    }

    u64 settings_program_id = 0;
    if (app_loader) {
        app_loader->ReadProgramId(settings_program_id);
    }
    if (settings_program_id == 0) {
        std::string unused_title;
        ReadRomInfo(path, settings_program_id, unused_title);
    }
    LOG_INFO(Frontend, "Per-game settings: title {:016X}", settings_program_id);
    ApplyPerGameConfig(settings_program_id);

    // The layout last in use comes back, whatever game it was chosen in.
    if (s_saved_layout >= 0 && s_saved_layout < static_cast<int>(s_layout_presets.size())) {
        s_layout_index = static_cast<std::size_t>(s_saved_layout);
        ApplyCurrentLayout();
    }
    system.ApplySettings();
    Settings::LogSettings();

    // Hand text input to Horizon's swkbd.
    Frontend::RegisterDefaultApplets(system);
    RegisterKeyboard(system);
    RegisterMovieCpuThrottle(system);

    // Transfer ownership of the window context from the main thread to the emulation thread.
    auto* window = GetEmuWindow();
    if (!window) {
        LOG_CRITICAL(Frontend, "No EmuWindow available");
        return false;
    }
    window->DoneCurrent();

    s_stop = false;
    s_emu_thread = std::thread(EmuThread, path);
    return true;
}

bool IsRunning() {
    return !s_stop;
}

void SetEmulationPaused(bool paused) {
    s_paused.store(paused, std::memory_order_relaxed);
}

bool IsEmulationPaused() {
    return s_paused.load(std::memory_order_relaxed);
}

void StepScreenLayout(int delta) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    const int count = static_cast<int>(s_layout_presets.size());
    s_layout_index = static_cast<std::size_t>(((static_cast<int>(s_layout_index) + delta) % count +
                                               count) %
                                              count);
    ApplyCurrentLayout();
}

bool IsOverlayScreenLayout() {
    return Settings::values.layout_option.GetValue() == Settings::LayoutOption::OverlayScreen;
}

void StepOverlayScreenPosition(int delta) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    const int count = static_cast<int>(s_overlay_position_names.size());
    const int current = static_cast<int>(Settings::values.overlay_screen_position.GetValue());
    Settings::values.overlay_screen_position =
        static_cast<Settings::SmallScreenPosition>(((current + delta) % count + count) % count);
    s_layout_update_pending.store(true, std::memory_order_release);
}

const char* OverlayScreenPositionName() {
    const auto position = static_cast<std::size_t>(
        Settings::values.overlay_screen_position.GetValue());
    return position < s_overlay_position_names.size() ? s_overlay_position_names[position] : "";
}

void StepOverlayScreenSize(int delta) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    Settings::values.overlay_screen_size = static_cast<u16>(std::max(
        0, Settings::values.overlay_screen_size.GetValue() + delta * kOverlaySizeStep));
    s_layout_update_pending.store(true, std::memory_order_release);
}

int GetOverlayScreenSize() {
    return Settings::values.overlay_screen_size.GetValue();
}

void StepOverlayScreenOpacity(int delta) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    Settings::values.overlay_screen_opacity = static_cast<u16>(std::max(
        0, Settings::values.overlay_screen_opacity.GetValue() + delta * kOverlayOpacityStep));
    s_layout_update_pending.store(true, std::memory_order_release);
}

int GetOverlayScreenOpacity() {
    return Settings::values.overlay_screen_opacity.GetValue();
}

void StepScreenGap(int delta) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    Settings::values.screen_gap =
        std::max(0, Settings::values.screen_gap.GetValue() + delta * kScreenGapStep);
    s_layout_update_pending.store(true, std::memory_order_release);
}

int GetScreenGap() {
    return Settings::values.screen_gap.GetValue();
}

bool RequestLayoutUpdate() {
    if (!Core::System::GetInstance().IsPoweredOn()) {
        return false;
    }
    s_layout_update_pending.store(true, std::memory_order_release);
    return true;
}

void CycleScreenLayout() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    const std::uint32_t mask = s_layout_cycle_mask.load(std::memory_order_relaxed);
    const int count = static_cast<int>(s_layout_presets.size());
    // Advance to the next preset that is enabled in R3's rotation.
    for (int step = 1; step <= count; ++step) {
        const int idx = (static_cast<int>(s_layout_index) + step) % count;
        if ((mask & (1u << idx)) != 0) {
            s_layout_index = static_cast<std::size_t>(idx);
            ApplyCurrentLayout();
            return;
        }
    }
}

void SetSharedScreenLayout(int which) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }
    // What the user had before a receiver asked for a single screen here.
    static bool overridden = false;
    static Settings::LayoutOption saved_option{};
    static bool saved_swap = false;
    if (which == 1 || which == 2) {
        if (!overridden) {
            saved_option = Settings::values.layout_option.GetValue();
            saved_swap = Settings::values.swap_screen.GetValue();
            overridden = true;
        }
        Settings::values.layout_option = which == 1 ? Settings::LayoutOption::TopScreenOnly
                                                    : Settings::LayoutOption::BottomScreenOnly;
    } else if (overridden) {
        Settings::values.layout_option = saved_option;
        Settings::values.swap_screen = saved_swap;
        overridden = false;
    } else {
        return;
    }
    SyncLayoutIndex();
    s_layout_update_pending.store(true, std::memory_order_release);
}

void ToggleSwapScreens() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    // The single-screen layouts ignore swap_screen since there's only one screen.
    switch (Settings::values.layout_option.GetValue()) {
    case Settings::LayoutOption::TopScreenOnly:
        Settings::values.layout_option = Settings::LayoutOption::BottomScreenOnly;
        break;
    case Settings::LayoutOption::BottomScreenOnly:
        Settings::values.layout_option = Settings::LayoutOption::TopScreenOnly;
        break;
    default:
        Settings::values.swap_screen = !Settings::values.swap_screen.GetValue();
        break;
    }

    SyncLayoutIndex();
    s_layout_update_pending.store(true, std::memory_order_release);
}

bool IsFullscreenStretchEnabled() {
    return Settings::values.screen_top_stretch.GetValue() &&
           Settings::values.screen_bottom_stretch.GetValue();
}

void SetFullscreenStretchEnabled(bool enabled) {
    Settings::values.screen_top_stretch = enabled;
    Settings::values.screen_bottom_stretch = enabled;
    if (Core::System::GetInstance().IsPoweredOn()) {
        s_layout_update_pending.store(true, std::memory_order_release);
    }
}

const char* CurrentScreenLayoutName() {
    return s_layout_presets[s_layout_index].name;
}

int GetScreenLayoutCount() {
    return static_cast<int>(s_layout_presets.size());
}

const char* GetScreenLayoutName(int index) {
    if (index < 0 || index >= static_cast<int>(s_layout_presets.size())) {
        return "";
    }
    return s_layout_presets[index].name;
}

int GetScreenLayoutIndex() {
    SyncLayoutIndex();
    return static_cast<int>(s_layout_index);
}

int GetSavedScreenLayout() {
    if (Core::System::GetInstance().IsPoweredOn()) {
        s_saved_layout = GetScreenLayoutIndex(); // Whatever is on screen now.
    }
    return s_saved_layout;
}

void SetSavedScreenLayout(int index) {
    s_saved_layout = index;
}

void SetScreenLayoutIndex(int index) {
    if (!Core::System::GetInstance().IsPoweredOn() || index < 0 ||
        index >= static_cast<int>(s_layout_presets.size())) {
        return;
    }
    s_layout_index = static_cast<std::size_t>(index);
    ApplyCurrentLayout();
}

std::uint32_t GetLayoutCycleMask() {
    return s_layout_cycle_mask.load(std::memory_order_relaxed);
}

void SetLayoutCycleMask(std::uint32_t mask) {
    const std::uint32_t all = (1u << s_layout_presets.size()) - 1;
    s_layout_cycle_mask.store(mask & all, std::memory_order_relaxed);
}

bool IsMovieThrottleEnabled() {
    return s_movie_throttle_enabled.load(std::memory_order_relaxed);
}

void SetMovieThrottleEnabled(bool enabled) {
    s_movie_throttle_enabled.store(enabled, std::memory_order_relaxed);
    auto& system = Core::System::GetInstance();
    if (!enabled) {
        RestoreMovieCpuClock(system);
    } else if (s_movie_playback_detected.load(std::memory_order_relaxed)) {
        ApplyMovieCpuThrottle(system);
    }
}

std::int32_t GetMovieThrottleClockPercentage() {
    return s_movie_throttle_clock_percentage.load(std::memory_order_relaxed);
}

void SetMovieThrottleClockPercentage(std::int32_t percentage) {
    percentage = std::clamp(percentage, kMovieThrottleClockMin, kMovieThrottleClockMax);
    s_movie_throttle_clock_percentage.store(percentage, std::memory_order_relaxed);
    if (s_movie_throttle_active.load(std::memory_order_relaxed)) {
        ApplyMovieCpuThrottle(Core::System::GetInstance());
    }
}

std::string SaveStateSlotName(unsigned int slot) {
    return slot == 0 ? "Quick" : fmt::format("Slot {}", slot);
}

std::string SaveStateSlotStatus(unsigned int slot) {
    u64 program_id = 0;
    u64 movie_id = 0;
    if (!CurrentSaveStateKey(program_id, movie_id)) {
        return {};
    }

    for (const auto& info : Core::ListSaveStates(program_id, movie_id)) {
        if (info.slot != slot) {
            continue;
        }
        const auto time = static_cast<std::time_t>(info.time);
        std::tm tm{};
        if (localtime_r(&time, &tm) == nullptr) {
            return "Used";
        }
        std::string status = fmt::format("{:02}/{:02} {:02}:{:02}", tm.tm_mday, tm.tm_mon + 1,
                                         tm.tm_hour, tm.tm_min);
        if (info.status == Core::SaveStateInfo::ValidationStatus::RevisionMismatch) {
            status += " (old)";
        }
        return status;
    }
    return {};
}

bool RequestSaveState(unsigned int slot) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn() || slot >= Core::SaveStateSlotCount) {
        return false;
    }
    return system.SendSignal(Core::System::Signal::Save, slot);
}

bool RequestLoadState(unsigned int slot) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn() || slot >= Core::SaveStateSlotCount) {
        return false;
    }
    return system.SendSignal(Core::System::Signal::Load, slot);
}

bool DeleteSaveState(unsigned int slot) {
    u64 program_id = 0;
    u64 movie_id = 0;
    if (!CurrentSaveStateKey(program_id, movie_id) || slot >= Core::SaveStateSlotCount) {
        return false;
    }
    const std::string path = Core::GetSaveStatePath(program_id, movie_id, slot);
    return FileUtil::Exists(path) && FileUtil::Delete(path);
}

bool LoadFailed() {
    return !s_load_ok;
}

bool ArticDisconnected() {
    return s_artic_disconnected;
}

bool OutOfMemoryAtLoad() {
    return s_out_of_memory;
}

void StopRom() {
    RestoreInstantLog();
    GetSavedScreenLayout(); // Remember the layout this game ends in.
    // Switch 2 bring-up: closing a game has hung on a black screen at least once, with the
    // normal log cut short. These go straight to log/boot.txt, so the next time it happens
    // the last line says how far the shutdown got.
    EXIT_MARK("X1 StopRom: stopping the emulation thread");
    s_stop = true;
    s_paused = false;
    CancelKeyboard();
    if (s_emu_thread.joinable()) {
        s_emu_thread.join();
    }
    EXIT_MARK("X2 emulation thread joined (shader cache saved)");
    // Tear the core down after the window context current.
    auto* window = GetEmuWindow();
    if (window) {
        window->MakeCurrent();
    }
    auto& system = Core::System::GetInstance();
    system.ResetMoviePlaybackState();
    if (system.IsPoweredOn()) {
        EXIT_MARK("X3 system.Shutdown() begin");
        system.Shutdown();
        EXIT_MARK("X4 system.Shutdown() done");
    }
    system.EjectCartridge();
    ClearPerGameConfig();
    EXIT_MARK("X5 StopRom done - back to the library");
}

} // namespace SwitchFrontend
