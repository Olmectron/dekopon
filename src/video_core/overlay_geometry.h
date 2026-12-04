// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <array>
#include <chrono>
#include <vector>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace Layout {
struct FramebufferLayout;
}

namespace VideoCore {

/// One overlay's geometry: triangles in clip space, textured from the overlay font's atlas
/// (renderer_vulkan/overlay_font.h, one byte of coverage per texel; its white texel fills
/// rectangles), drawn in batches of one colour each.
struct OverlayMesh {
    struct Batch {
        std::array<float, 4> color;
        u32 first; // First vertex.
        u32 count; // Vertices.
    };
    static constexpr int FloatsPerVertex = 4; // x, y, u, v
    std::vector<float> verts;
    std::vector<Batch> batches;

    bool Empty() const {
        return batches.empty() || verts.empty();
    }
};

/// The overlays drawn over the game (frame rate, shader notice, toasts and the quick menu),
/// built the same way for every GPU renderer (Vulkan, deko3d).
class OverlayGeometry {
public:
    explicit OverlayGeometry(Core::System& system_) : system{system_} {}

    /// resolution_scale: the renderer's (RendererBase::GetResolutionScaleFactor), for the
    /// "show resolution" reading.
    OverlayMesh BuildFps(const Layout::FramebufferLayout& layout, u32 resolution_scale);
    OverlayMesh BuildShaderNotice(const Layout::FramebufferLayout& layout);
    OverlayMesh BuildToast(const Layout::FramebufferLayout& layout);
    OverlayMesh BuildQuickMenu(const Layout::FramebufferLayout& layout);

private:
    Core::System& system;
    float overlay_game_fps = 0.0f;
    std::chrono::steady_clock::time_point overlay_last_update{};
    // Keeps the shader-compile notice on screen for a short tail after the last build so
    // one can actually read it.
    std::chrono::steady_clock::time_point shader_notice_until{};
    // The run of builds being shown: the finished count when it began, and whether it
    // grew into a backlog, which is shown with its progress whatever the setting says.
    bool shader_notice_active = false;
    bool shader_notice_backlog = false;
    u32 shader_notice_base = 0;
    u32 shader_notice_done = 0;
    u32 shader_notice_total = 0;
};

} // namespace VideoCore
