// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// The overlays' geometry, moved here from renderer_vulkan.cpp so the deko3d renderer draws the
// same overlays (the quick menu above all: without it the menu paused the game unseen).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/framebuffer_layout.h"
#include "video_core/overlay.h"
#include "video_core/overlay_geometry.h"
#include "video_core/renderer_vulkan/overlay_font.h"
#include "video_core/shader_precompile.h"

namespace VideoCore {

namespace OverlayFont = Vulkan::OverlayFont;

namespace {
struct OverlayCanvas {
    float width;
    float height;
    u32 rotation; // Degrees clockwise.

    // Font sizes key off the short edge so text keeps its size when the canvas turns.
    float ShortEdge() const {
        return std::min(width, height);
    }
};

OverlayCanvas MakeOverlayCanvas(const Layout::FramebufferLayout& layout) {
    const u32 rotation = VideoCore::GetOverlayRotation();
    const bool upright = rotation == 90 || rotation == 270;
    return {static_cast<float>(upright ? layout.height : layout.width),
            static_cast<float>(upright ? layout.width : layout.height), rotation};
}

// Builds overlay geometry in canvas pixels.
class OverlayBuilder {
public:
    OverlayBuilder(std::vector<float>& verts, const OverlayCanvas& canvas)
        : verts{verts}, canvas{canvas} {
        const bool upright = canvas.rotation == 90 || canvas.rotation == 270;
        inv_w = 2.0f / (upright ? canvas.height : canvas.width);
        inv_h = 2.0f / (upright ? canvas.width : canvas.height);
    }

    u32 VertexCount() const {
        return static_cast<u32>(verts.size() / kFloatsPerVertex);
    }

    void AddRect(float x0, float y0, float x1, float y1) {
        PushQuad(x0, y0, x1, y1, OverlayFont::kWhiteU, OverlayFont::kWhiteV, OverlayFont::kWhiteU,
                 OverlayFont::kWhiteV);
    }

    // Width in output pixels that a string occupies.
    static float Measure(std::string_view text, float scale) {
        float width = 0.0f;
        for (char c : text) {
            width += OverlayFont::GlyphFor(c).xadvance * scale;
        }
        return width;
    }

    // Draws a string with its line box's top-left at (ox, oy).
    void AddText(float ox, float oy, std::string_view text, float scale) {
        float pen = ox;
        for (char c : text) {
            const OverlayFont::Glyph& g = OverlayFont::GlyphFor(c);
            if (g.w > 0.0f && g.h > 0.0f) {
                const float qx = pen + g.xoff * scale;
                const float qy = oy + g.yoff * scale;
                PushQuad(qx, qy, qx + g.w * scale, qy + g.h * scale, g.u0, g.v0, g.u1, g.v1);
            }
            pen += g.xadvance * scale;
        }
    }

private:
    static constexpr int kFloatsPerVertex = 4;

    void PushQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
        const std::array<float, 2> tl = Project(x0, y0);
        const std::array<float, 2> tr = Project(x1, y0);
        const std::array<float, 2> br = Project(x1, y1);
        const std::array<float, 2> bl = Project(x0, y1);
        const auto push = [this](const std::array<float, 2>& p, float u, float v) {
            verts.insert(verts.end(), {p[0], p[1], u, v});
        };
        push(tl, u0, v0);
        push(tr, u1, v0);
        push(br, u1, v1);
        push(tl, u0, v0);
        push(br, u1, v1);
        push(bl, u0, v1);
    }

    // Canvas pixels to clip space.
    std::array<float, 2> Project(float x, float y) const {
        float px = x;
        float py = y;
        switch (canvas.rotation) {
        case 90:
            px = canvas.height - y;
            py = x;
            break;
        case 180:
            px = canvas.width - x;
            py = canvas.height - y;
            break;
        case 270:
            px = y;
            py = canvas.width - x;
            break;
        default:
            break;
        }
        return {px * inv_w - 1.0f, py * inv_h - 1.0f};
    }

    std::vector<float>& verts;
    OverlayCanvas canvas;
    float inv_w;
    float inv_h;
};
} // namespace

OverlayMesh OverlayGeometry::BuildFps(const Layout::FramebufferLayout& layout,
                                      u32 resolution_scale) {
    const bool show_fps = Settings::values.show_fps.GetValue();
    const bool show_resolution = VideoCore::g_show_resolution.load(std::memory_order_relaxed);
    if (!show_fps && !show_resolution) {
        return {};
    }

    // Refresh the frame rate a couple of times a second so the reading stays legible.
    const auto now = std::chrono::steady_clock::now();
    if (overlay_last_update.time_since_epoch().count() == 0 ||
        now - overlay_last_update >= std::chrono::milliseconds(500)) {
#ifdef __SWITCH__
        overlay_game_fps = static_cast<float>(system.GetLastPerfStats().game_fps);
#else
        overlay_game_fps = static_cast<float>(system.GetAndResetPerfStats().game_fps);
#endif
        overlay_last_update = now;
    }

    char text[64];
    int length = 0;
    if (show_fps) {
        const int fps = std::clamp(static_cast<int>(std::lround(overlay_game_fps)), 0, 999);
        length = std::snprintf(text, sizeof(text), "FPS %d", fps);
    }
    if (show_resolution) {
        // The render scale and what it makes of the top screen's 400 x 240.
        const int factor = static_cast<int>(resolution_scale);
        std::snprintf(text + length, sizeof(text) - static_cast<std::size_t>(length),
                      "%s%dx %dx%d", length > 0 ? "  " : "", factor, 400 * factor,
                      240 * factor);
    }

    const OverlayCanvas canvas = MakeOverlayCanvas(layout);
    const float w = canvas.width;
    const float h = canvas.height;
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    // Font em size scaled to the output so the counter stays a consistent size everywhere.
    const float em = std::max(14.0f, std::round(canvas.ShortEdge() / 32.0f));
    const float scale = em / OverlayFont::kBakePixelHeight;
    const float margin = std::round(em * 0.6f);
    const float pad = std::round(em * 0.35f);

    // A *tasteful* box around the menu.
    float ink_top = OverlayFont::kAscent;
    float ink_bottom = 0.0f;
    for (const char* p = text; *p != '\0'; ++p) {
        const OverlayFont::Glyph& g = OverlayFont::GlyphFor(*p);
        if (g.h > 0.0f) {
            ink_top = std::min(ink_top, g.yoff);
            ink_bottom = std::max(ink_bottom, g.yoff + g.h);
        }
    }

    std::vector<float> verts;
    verts.reserve(256);
    OverlayBuilder builder{verts, canvas};

    const float text_w = OverlayBuilder::Measure(text, scale);

    builder.AddRect(margin - pad, margin + ink_top * scale - pad, margin + text_w + pad,
                    margin + ink_bottom * scale + pad);
    const u32 box_vertices = builder.VertexCount();

    builder.AddText(margin, margin, text, scale);
    const u32 glyph_vertices = builder.VertexCount() - box_vertices;

    constexpr std::array<float, 4> box_color = {0.0f, 0.0f, 0.0f, 0.55f};
    constexpr std::array<float, 4> text_color = {0.53f, 1.0f, 0.53f, 1.0f};

    if (verts.empty()) {
        return {};
    }
    OverlayMesh overlay;
    overlay.verts = std::move(verts);
    overlay.batches.push_back({box_color, 0, box_vertices});
    if (glyph_vertices > 0) {
        overlay.batches.push_back({text_color, box_vertices, glyph_vertices});
    }
    return overlay;
}

OverlayMesh OverlayGeometry::BuildShaderNotice(const Layout::FramebufferLayout& layout) {
    // A game that starts with its shaders still to build has hundreds queued, built in
    // the background while it runs. That is said in this corner with a count, whatever
    // the setting: without it, things missing from the picture look like a fault.
    constexpr u32 BACKLOG = 24;
    const u32 pending = VideoCore::GetPendingShaderCompiles();
    const u32 finished = VideoCore::GetFinishedShaderCompiles();
    const auto now = std::chrono::steady_clock::now();
    if (pending > 0) {
        if (!shader_notice_active) {
            shader_notice_active = true;
            shader_notice_backlog = false;
            shader_notice_base = finished;
        }
        shader_notice_done = finished - shader_notice_base;
        shader_notice_total = shader_notice_done + pending;
        if (shader_notice_total >= BACKLOG) {
            shader_notice_backlog = true;
        }
        shader_notice_until = now + std::chrono::milliseconds(500);
    } else if (shader_notice_active) {
        shader_notice_done = shader_notice_total;
        if (now >= shader_notice_until) {
            shader_notice_active = false;
        }
    }
    if (now >= shader_notice_until) {
        return {};
    }
    if (!shader_notice_backlog && !Settings::values.show_shader_compile_notice.GetValue()) {
        return {};
    }
    // The wait before a game has its own message, in the middle of the screen.
    if (VideoCore::g_precompile_active.load(std::memory_order_relaxed)) {
        return {};
    }

    char text[48];
    if (shader_notice_backlog) {
        std::snprintf(text, sizeof(text), "Building shaders  %u/%u", shader_notice_done,
                      shader_notice_total);
    } else if (pending > 0) {
        std::snprintf(text, sizeof(text), "Compiling shaders  %u", pending);
    } else {
        std::snprintf(text, sizeof(text), "Compiling shaders");
    }

    const OverlayCanvas canvas = MakeOverlayCanvas(layout);
    const float w = canvas.width;
    const float h = canvas.height;
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    const float em = std::max(14.0f, std::round(canvas.ShortEdge() / 32.0f));
    const float scale = em / OverlayFont::kBakePixelHeight;
    const float margin = std::round(em * 0.6f);
    const float pad = std::round(em * 0.35f);

    float ink_top = OverlayFont::kAscent;
    float ink_bottom = 0.0f;
    for (const char* p = text; *p != '\0'; ++p) {
        const OverlayFont::Glyph& g = OverlayFont::GlyphFor(*p);
        if (g.h > 0.0f) {
            ink_top = std::min(ink_top, g.yoff);
            ink_bottom = std::max(ink_bottom, g.yoff + g.h);
        }
    }

    std::vector<float> verts;
    verts.reserve(256);
    OverlayBuilder builder{verts, canvas};

    const float text_w = OverlayBuilder::Measure(text, scale);

    // Anchor the box to the bottom-left so it stays clear of the FPS counter.
    const float ox = margin;
    const float oy = h - margin - pad - ink_bottom * scale;

    builder.AddRect(ox - pad, oy + ink_top * scale - pad, ox + text_w + pad,
                    oy + ink_bottom * scale + pad);
    const u32 box_vertices = builder.VertexCount();

    builder.AddText(ox, oy, text, scale);
    const u32 glyph_vertices = builder.VertexCount() - box_vertices;

    constexpr std::array<float, 4> box_color = {0.0f, 0.0f, 0.0f, 0.55f};
    constexpr std::array<float, 4> text_color = {1.0f, 0.82f, 0.35f, 1.0f};

    if (verts.empty()) {
        return {};
    }
    OverlayMesh overlay;
    overlay.verts = std::move(verts);
    overlay.batches.push_back({box_color, 0, box_vertices});
    if (glyph_vertices > 0) {
        overlay.batches.push_back({text_color, box_vertices, glyph_vertices});
    }
    return overlay;
}

OverlayMesh OverlayGeometry::BuildToast(const Layout::FramebufferLayout& layout) {
    const std::string text = VideoCore::GetOverlayToast();
    if (text.empty()) {
        return {};
    }

    const OverlayCanvas canvas = MakeOverlayCanvas(layout);
    const float w = canvas.width;
    const float h = canvas.height;
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    const float em = std::max(16.0f, std::round(canvas.ShortEdge() / 28.0f));
    const float scale = em / OverlayFont::kBakePixelHeight;
    const float margin = std::round(em * 1.2f);
    const float pad = std::round(em * 0.45f);

    float ink_top = OverlayFont::kAscent;
    float ink_bottom = 0.0f;
    for (const char c : text) {
        const OverlayFont::Glyph& g = OverlayFont::GlyphFor(c);
        if (g.h > 0.0f) {
            ink_top = std::min(ink_top, g.yoff);
            ink_bottom = std::max(ink_bottom, g.yoff + g.h);
        }
    }

    std::vector<float> verts;
    verts.reserve(512);
    OverlayBuilder builder{verts, canvas};

    const float text_w = OverlayBuilder::Measure(text, scale);

    // Bottom centre, above the shader notice's row.
    const float ox = std::round((w - text_w) / 2.0f);
    const float oy = h - margin - pad - ink_bottom * scale;

    builder.AddRect(ox - pad, oy + ink_top * scale - pad, ox + text_w + pad,
                    oy + ink_bottom * scale + pad);
    const u32 box_vertices = builder.VertexCount();

    builder.AddText(ox, oy, text, scale);
    const u32 glyph_vertices = builder.VertexCount() - box_vertices;

    constexpr std::array<float, 4> box_color = {0.05f, 0.06f, 0.08f, 0.85f};
    constexpr std::array<float, 4> text_color = {1.0f, 1.0f, 1.0f, 1.0f};

    if (verts.empty()) {
        return {};
    }
    OverlayMesh overlay;
    overlay.verts = std::move(verts);
    overlay.batches.push_back({box_color, 0, box_vertices});
    if (glyph_vertices > 0) {
        overlay.batches.push_back({text_color, box_vertices, glyph_vertices});
    }
    return overlay;
}

OverlayMesh OverlayGeometry::BuildQuickMenu(const Layout::FramebufferLayout& layout) {
    if (!VideoCore::IsOverlayMenuVisible()) {
        return {};
    }
    const VideoCore::OverlayMenuState state = VideoCore::GetOverlayMenuState();
    if (!state.visible) {
        return {};
    }

    const OverlayCanvas canvas = MakeOverlayCanvas(layout);
    const float w = canvas.width;
    const float h = canvas.height;
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    std::vector<float> verts;
    verts.reserve(2048);
    OverlayBuilder builder{verts, canvas};

    // Font em size scaled to the output so the menu is a consistent size everywhere.
    const float em = std::max(18.0f, std::round(canvas.ShortEdge() / 26.0f));
    const float title_em = std::round(em * 1.18f);
    const float scale = em / OverlayFont::kBakePixelHeight;
    const float title_scale = title_em / OverlayFont::kBakePixelHeight;
    const float line_h = OverlayFont::kLineHeight * scale;
    const float title_line_h = OverlayFont::kLineHeight * title_scale;
    const float row_h = std::round(line_h * 1.5f);
    const float footer_h = line_h;
    const float pad = std::round(em * 0.9f);
    const float sep_gap = std::round(row_h * 0.4f);
    const float col_gap = em * 1.4f;

    // The home screen: full-screen cells laid out by the frontend.
    if (state.home) {
        using Rgba = std::array<float, 4>;
        const bool light = state.light;
        std::vector<OverlayMesh::Batch> batches;
        const auto emit = [&](const Rgba& color, u32 start) {
            const u32 count = builder.VertexCount() - start;
            if (count > 0) {
                batches.push_back({color, start, count});
            }
        };
        const Rgba c_scrim = light ? Rgba{0.90f, 0.90f, 0.90f, 0.88f} : Rgba{0.06f, 0.06f, 0.06f, 0.82f};
        const Rgba c_cell = light ? Rgba{1.0f, 1.0f, 1.0f, 0.97f} : Rgba{0.224f, 0.224f, 0.224f, 0.97f};
        const Rgba c_primary = light ? Rgba{0.184f, 0.310f, 0.933f, 1.0f} : Rgba{0.0f, 0.878f, 0.753f, 1.0f};
        const Rgba c_danger = light ? Rgba{0.840f, 0.190f, 0.190f, 1.0f} : Rgba{0.720f, 0.220f, 0.220f, 1.0f};
        const Rgba c_focus = light ? Rgba{0.0f, 0.745f, 0.863f, 1.0f} : Rgba{0.361f, 0.902f, 1.0f, 1.0f};
        const Rgba c_text = light ? Rgba{0.176f, 0.176f, 0.176f, 1.0f} : Rgba{1.0f, 1.0f, 1.0f, 1.0f};
        const Rgba c_dim = light ? Rgba{0.424f, 0.424f, 0.424f, 1.0f} : Rgba{0.659f, 0.659f, 0.659f, 1.0f};
        const Rgba c_on_primary = light ? Rgba{1.0f, 1.0f, 1.0f, 1.0f} : Rgba{0.102f, 0.102f, 0.102f, 1.0f};
        const Rgba c_on_danger = {1.0f, 1.0f, 1.0f, 1.0f};
        const Rgba c_screen_b = light ? Rgba{0.62f, 0.62f, 0.62f, 1.0f} : Rgba{0.60f, 0.60f, 0.60f, 1.0f};
        const Rgba c_picture = light ? Rgba{0.90f, 0.90f, 0.90f, 1.0f} : Rgba{0.14f, 0.14f, 0.14f, 1.0f};

        const int cell_count = static_cast<int>(state.cells.size());
        const auto fit = [&](std::string text, float text_scale, float room) {
            while (text.size() > 4 && OverlayBuilder::Measure(text, text_scale) > room) {
                text.resize(text.size() - 4);
                text += "...";
            }
            return text;
        };
        const float ring = std::max(3.0f, std::round(em / 7.0f));
        const float tile_label_scale = scale * 0.60f;
        const float tile_label_h = OverlayFont::kLineHeight * tile_label_scale + em * 0.35f;

        {
            const u32 s = builder.VertexCount();
            builder.AddRect(0.0f, 0.0f, w, h);
            emit(c_scrim, s);
        }
        // The focus ring goes under the cell it surrounds.
        if (state.cell_selected >= 0 && state.cell_selected < cell_count) {
            const auto& cell = state.cells[state.cell_selected];
            const u32 s = builder.VertexCount();
            builder.AddRect(cell.x * w - ring, cell.y * h - ring, (cell.x + cell.w) * w + ring,
                            (cell.y + cell.h) * h + ring);
            emit(c_focus, s);
        }
        // The layout in use keeps a thin accent frame.
        {
            const u32 s = builder.VertexCount();
            for (int i = 0; i < cell_count; ++i) {
                const auto& cell = state.cells[i];
                if (cell.style == 3 && cell.active && i != state.cell_selected) {
                    builder.AddRect(cell.x * w - 2.0f, cell.y * h - 2.0f, (cell.x + cell.w) * w + 2.0f,
                                    (cell.y + cell.h) * h + 2.0f);
                }
            }
            emit(c_primary, s);
        }
        for (int style = 0; style < 4; ++style) {
            const u32 s = builder.VertexCount();
            for (const auto& cell : state.cells) {
                if (cell.style == style) {
                    builder.AddRect(cell.x * w, cell.y * h, (cell.x + cell.w) * w, (cell.y + cell.h) * h);
                }
            }
            emit(style == 1 ? c_primary : style == 2 ? c_danger : c_cell, s);
        }
        // Layout tiles: a little picture of where the two screens go.
        const auto picture_of = [&](const VideoCore::OverlayCell& cell, float& px, float& py,
                                    float& pw, float& ph) {
            const float pad = em * 0.30f;
            px = cell.x * w + pad;
            py = cell.y * h + pad;
            pw = cell.w * w - 2.0f * pad;
            ph = cell.h * h - 2.0f * pad - tile_label_h;
        };
        {
            const u32 s = builder.VertexCount();
            for (const auto& cell : state.cells) {
                if (cell.style == 3) {
                    float px, py, pw, ph;
                    picture_of(cell, px, py, pw, ph);
                    builder.AddRect(px, py, px + pw, py + ph);
                }
            }
            emit(c_picture, s);
        }
        for (int pass = 0; pass < 2; ++pass) {
            const u32 s = builder.VertexCount();
            for (const auto& cell : state.cells) {
                if (cell.style != 3) {
                    continue;
                }
                float px, py, pw, ph;
                picture_of(cell, px, py, pw, ph);
                // The bottom screen goes on top: one layout draws it over the top screen.
                const float* r = pass == 0 ? cell.top_screen : cell.bottom_screen;
                if (r[2] > 0.0f) {
                    builder.AddRect(px + r[0] * pw, py + r[1] * ph, px + (r[0] + r[2]) * pw,
                                    py + (r[1] + r[3]) * ph);
                }
            }
            emit(pass == 0 ? c_primary : c_screen_b, s);
        }
        // Labels, by colour: plain cells and tiles, then what sits on the accent, on red, and
        // the dim second lines.
        const auto draw_labels = [&](int which) {
            const u32 s = builder.VertexCount();
            for (const auto& cell : state.cells) {
                const float cx0 = cell.x * w, cy0 = cell.y * h, cw = cell.w * w, ch = cell.h * h;
                if (cell.style == 3) {
                    if (which != 0) {
                        continue;
                    }
                    const std::string text = fit(cell.label, tile_label_scale, cw - em * 0.5f);
                    builder.AddText(
                        std::round(cx0 + (cw - OverlayBuilder::Measure(text, tile_label_scale)) / 2.0f),
                        std::round(cy0 + ch - tile_label_h), text, tile_label_scale);
                    continue;
                }
                const bool big = cell.style == 1;
                const float label_scale = big ? scale * 1.05f : scale * 0.78f;
                const float sub_scale = scale * 0.60f;
                const float label_h = OverlayFont::kLineHeight * label_scale;
                const float sub_h = cell.sub.empty() ? 0.0f : OverlayFont::kLineHeight * sub_scale;
                const float top = cy0 + (ch - label_h - sub_h) / 2.0f;
                const int label_group = cell.style == 1 ? 1 : cell.style == 2 ? 2 : 0;
                if (which == label_group) {
                    const std::string text = fit(cell.label, label_scale, cw - em);
                    builder.AddText(
                        std::round(cx0 + (cw - OverlayBuilder::Measure(text, label_scale)) / 2.0f),
                        std::round(top), text, label_scale);
                }
                // Second lines: dim on plain cells, in the label's colour on coloured ones.
                const int sub_group = cell.style == 0 ? 3 : label_group;
                if (which == sub_group && !cell.sub.empty()) {
                    const std::string text = fit(cell.sub, sub_scale, cw - em);
                    builder.AddText(
                        std::round(cx0 + (cw - OverlayBuilder::Measure(text, sub_scale)) / 2.0f),
                        std::round(top + label_h), text, sub_scale);
                }
            }
            emit(which == 0 ? c_text : which == 1 ? c_on_primary : which == 2 ? c_on_danger : c_dim, s);
        };
        for (int which = 0; which < 4; ++which) {
            draw_labels(which);
        }
        for (int tone = 0; tone < 3; ++tone) {
            const u32 s = builder.VertexCount();
            for (const auto& text : state.texts) {
                if (text.tone != tone) {
                    continue;
                }
                const float text_scale = scale * text.scale;
                const float x = text.centred
                                    ? text.x * w - OverlayBuilder::Measure(text.text, text_scale) / 2.0f
                                    : text.x * w;
                builder.AddText(std::round(x), std::round(text.y * h), text.text, text_scale);
            }
            emit(tone == 0 ? c_text : tone == 1 ? c_dim : c_primary, s);
        }
        if (!state.hint.empty()) {
            const u32 s = builder.VertexCount();
            const float hint_scale = scale * 0.62f;
            builder.AddText(std::round((w - OverlayBuilder::Measure(state.hint, hint_scale)) / 2.0f),
                            std::round(h - OverlayFont::kLineHeight * hint_scale - em * 0.45f),
                            state.hint, hint_scale);
            emit(c_dim, s);
        }
        if (batches.empty()) {
            return {};
        }
        if (verts.empty()) {
            return {};
        }
        OverlayMesh home;
        home.verts = std::move(verts);
        home.batches = std::move(batches);
        return home;
    }

    // Size the panel to its contents and centre it.
    float max_row_w = 0.0f;
    for (const auto& item : state.items) {
        float rw = OverlayBuilder::Measure(item.label, scale);
        if (!item.value.empty()) {
            rw += col_gap + OverlayBuilder::Measure(item.value, scale);
        }
        max_row_w = std::max(max_row_w, rw);
    }
    const int n = static_cast<int>(state.items.size());
    const float inner_w = std::max({max_row_w, OverlayBuilder::Measure(state.title, title_scale),
                                    OverlayBuilder::Measure(state.hint, scale)});
    // The list of pages down the left side.
    const int section_count = static_cast<int>(state.sections.size());
    // The side list has to fit the sheet however many pages there are.
    const float sheet_h = std::round(0.90f * h);
    const float side_room = sheet_h - 2.0f * pad;
    const float side_slots = static_cast<float>(section_count) + 0.9f;
    const float side_row_h =
        std::min(std::round(line_h * 1.42f), std::floor(side_room / std::max(side_slots, 1.0f)));
    const float side_heading_h = std::round(side_row_h * 0.9f);
    const float side_scale = std::min(scale, side_row_h / (OverlayFont::kLineHeight * 1.18f));
    const float side_line_h = OverlayFont::kLineHeight * side_scale;
    const float small_scale = scale * 0.78f;
    float side_w = 0.0f;
    float side_h = 0.0f;
    bool has_advanced = false;
    for (const auto& section : state.sections) {
        side_w = std::max(side_w, OverlayBuilder::Measure(section.name, side_scale));
        side_h += side_row_h;
        has_advanced = has_advanced || section.advanced;
    }
    if (section_count > 0) {
        side_w = std::round(side_w + 2.6f * em);
        side_h += has_advanced ? side_heading_h : 0.0f;
    }
    const bool has_description = !state.description.empty();
    const float description_h = has_description ? line_h + sep_gap * 0.5f : 0.0f;
    // A sheet over most of the screen, whatever it holds: the same footing as the home
    // screen, not a box sized to its contents.
    (void)inner_w;
    const float panel_w = std::round(0.94f * w);
    const float content_w = panel_w - side_w;
    const float panel_h =
        std::max({pad + title_line_h + sep_gap + static_cast<float>(n) * row_h + sep_gap +
                      description_h + footer_h + pad,
                  side_h + 2.0f * pad, sheet_h});
    const float panel_x0 = std::round((w - panel_w) / 2.0f);
    const float panel_y0 = std::round((h - panel_h) / 2.0f);
    const float panel_x1 = panel_x0 + panel_w;
    const float panel_y1 = panel_y0 + panel_h;
    const float content_x0 = panel_x0 + side_w;

    std::vector<OverlayMesh::Batch> batches;
    const auto emit = [&](const std::array<float, 4>& color, u32 start) {
        const u32 count = builder.VertexCount() - start;
        if (count > 0) {
            batches.push_back({color, start, count});
        }
    };

    // The launcher's palette, dark or light.
    using Rgba = std::array<float, 4>;
    const bool light = state.light;
    const Rgba c_dim = {0.0f, 0.0f, 0.0f, light ? 0.35f : 0.55f};
    const Rgba c_panel = light ? Rgba{0.922f, 0.922f, 0.922f, 0.98f}
                               : Rgba{0.176f, 0.176f, 0.176f, 0.97f};
    const Rgba c_side = light ? Rgba{0.957f, 0.957f, 0.957f, 0.98f}
                              : Rgba{0.212f, 0.212f, 0.212f, 0.97f};
    const Rgba c_accent = light ? Rgba{0.804f, 0.804f, 0.804f, 1.0f}
                                : Rgba{0.306f, 0.306f, 0.306f, 1.0f};
    const Rgba c_highlight = light ? Rgba{0.184f, 0.310f, 0.933f, 1.0f}
                                   : Rgba{0.000f, 0.878f, 0.753f, 1.0f};
    const Rgba c_title = light ? Rgba{0.176f, 0.176f, 0.176f, 1.0f}
                               : Rgba{1.0f, 1.0f, 1.0f, 1.0f};
    const Rgba c_row = light ? Rgba{0.176f, 0.176f, 0.176f, 1.0f}
                             : Rgba{0.920f, 0.920f, 0.920f, 1.0f};
    const Rgba c_header = c_highlight;
    const Rgba c_sel = light ? Rgba{1.0f, 1.0f, 1.0f, 1.0f}
                             : Rgba{0.102f, 0.102f, 0.102f, 1.0f};
    const Rgba c_footer = light ? Rgba{0.424f, 0.424f, 0.424f, 1.0f}
                                : Rgba{0.659f, 0.659f, 0.659f, 1.0f};
    const Rgba c_warn = light ? Rgba{0.478f, 0.322f, 0.0f, 1.0f}
                              : Rgba{1.0f, 0.843f, 0.431f, 1.0f};

    // For touch: where each part is, as fractions of the menu's canvas.
    std::vector<VideoCore::OverlayHit> hits;
    hits.push_back({panel_x0 / w, panel_y0 / h, panel_x1 / w, panel_y1 / h, 2, 0});

    // Dim the running game.
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(0.0f, 0.0f, w, h);
        emit(c_dim, s);
    }
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(panel_x0, panel_y0, panel_x1, panel_y1);
        emit(c_panel, s);
    }

    if (section_count > 0) {
        {
            const u32 s = builder.VertexCount();
            builder.AddRect(panel_x0, panel_y0, content_x0, panel_y1);
            emit(c_side, s);
        }
        // Rows are placed once, then drawn by colour.
        std::vector<float> tops(static_cast<std::size_t>(section_count));
        float heading_top = -1.0f;
        float pen = panel_y0 + pad;
        for (int i = 0; i < section_count; ++i) {
            if (state.sections[i].advanced && heading_top < 0.0f) {
                heading_top = pen;
                pen += side_heading_h;
            }
            tops[static_cast<std::size_t>(i)] = pen;
            hits.push_back({panel_x0 / w, pen / h, content_x0 / w, (pen + side_row_h) / h, 1, i});
            pen += side_row_h;
        }
        const float text_x = panel_x0 + em * 1.3f;
        const auto text_y = [&](int i) {
            return std::round(tops[static_cast<std::size_t>(i)] + (side_row_h - side_line_h) / 2.0f);
        };
        const int active = state.active_section;
        // With the cursor in the list, a ring round the page it is on.
        if (state.side_focused && active >= 0 && active < section_count) {
            const u32 s = builder.VertexCount();
            const float top = tops[static_cast<std::size_t>(active)];
            const float ring = std::max(3.0f, std::round(em / 8.0f));
            builder.AddRect(panel_x0 + em * 0.5f - ring, top + 2.0f - ring,
                            content_x0 - em * 0.5f + ring, top + side_row_h - 2.0f + ring);
            emit(light ? Rgba{0.0f, 0.745f, 0.863f, 1.0f} : Rgba{0.361f, 0.902f, 1.0f, 1.0f}, s);
        }
        if (active >= 0 && active < section_count) {
            const u32 s = builder.VertexCount();
            const float top = tops[static_cast<std::size_t>(active)];
            builder.AddRect(panel_x0 + em * 0.5f, top + 2.0f, content_x0 - em * 0.5f,
                            top + side_row_h - 2.0f);
            emit(c_highlight, s);
        }
        {
            const u32 s = builder.VertexCount();
            for (int i = 0; i < section_count; ++i) {
                if (i != active) {
                    builder.AddText(text_x, text_y(i), state.sections[i].name, side_scale);
                }
            }
            emit(c_row, s);
        }
        if (active >= 0 && active < section_count) {
            const u32 s = builder.VertexCount();
            builder.AddText(text_x, text_y(active), state.sections[active].name, side_scale);
            emit(c_sel, s);
        }
        if (heading_top >= 0.0f) {
            const u32 s = builder.VertexCount();
            builder.AddRect(panel_x0 + em * 0.8f, heading_top + 2.0f, content_x0 - em * 0.8f,
                            heading_top + 2.0f + std::max(1.0f, std::round(em / 16.0f)));
            builder.AddText(text_x, std::round(heading_top + side_heading_h * 0.30f), "ADVANCED",
                            side_scale * 0.80f);
            emit(c_warn, s);
        }
    }

    // Walk down the panel building each section's vertical extents.
    float pen_y = panel_y0 + pad;
    const float title_x =
        std::round(content_x0 + pad);
    const float title_y = pen_y;
    pen_y += title_line_h + sep_gap * 0.5f;
    const float underline_y = std::round(pen_y);
    pen_y += sep_gap * 0.5f;
    const float rows_top = pen_y;
    pen_y = std::max(rows_top + static_cast<float>(n) * row_h + sep_gap * 0.5f,
                     panel_y1 - pad - footer_h - description_h - sep_gap * 0.5f);
    const float footer_line_y = std::round(pen_y);
    pen_y += sep_gap * 0.5f;
    const float description_y = pen_y;
    pen_y += description_h;
    const float footer_y = pen_y;

    // Title underline and footer separator.
    {
        const u32 s = builder.VertexCount();
        const float lx0 = content_x0 + pad;
        const float lx1 = panel_x1 - pad;
        const float th = std::max(1.0f, std::round(em / 12.0f));
        builder.AddRect(lx0, underline_y, lx1, underline_y + th);
        builder.AddRect(lx0, footer_line_y, lx1, footer_line_y + th);
        emit(c_accent, s);
    }

    const bool has_selection = n > 0 && state.selected >= 0 && state.selected < n &&
                               !state.items[state.selected].is_header;

    // Highlight bar behind the selected row.
    if (has_selection) {
        const u32 s = builder.VertexCount();
        const float top = rows_top + static_cast<float>(state.selected) * row_h;
        const float inset = std::round(row_h * 0.08f);
        builder.AddRect(content_x0 + pad * 0.5f, top + inset, panel_x1 - pad * 0.5f,
                        top + row_h - inset);
        emit(c_highlight, s);
    }

    // Title.
    {
        const u32 s = builder.VertexCount();
        builder.AddText(title_x, title_y, state.title, title_scale);
        emit(c_title, s);
    }

    const auto add_row = [&](int i) {
        const auto& item = state.items[i];
        const float top = rows_top + static_cast<float>(i) * row_h;
        const float ty = std::round(top + (row_h - line_h) / 2.0f);
        builder.AddText(content_x0 + pad, ty, item.label, scale);
        if (!item.value.empty()) {
            const float vx = panel_x1 - pad - OverlayBuilder::Measure(item.value, scale);
            builder.AddText(vx, ty, item.value, scale);
        }
    };

    // Draw non-selected rows, then the selected row brighter on top of its highlight.
    {
        const u32 s = builder.VertexCount();
        for (int i = 0; i < n; ++i) {
            if (i != state.selected && !state.items[i].is_header && !state.items[i].locked) {
                add_row(i);
            }
        }
        emit(c_row, s);
    }
    {
        const u32 s = builder.VertexCount();
        for (int i = 0; i < n; ++i) {
            if (i != state.selected && !state.items[i].is_header && state.items[i].locked) {
                add_row(i);
            }
        }
        emit(c_footer, s);
    }

    {
        const u32 s = builder.VertexCount();
        for (int i = 0; i < n; ++i) {
            if (!state.items[i].is_header) {
                continue;
            }
            add_row(i);
            const float top = rows_top + static_cast<float>(i) * row_h;
            const float rule_x0 = content_x0 + pad +
                                  OverlayBuilder::Measure(state.items[i].label, scale) + em * 0.6f;
            const float rule_x1 = panel_x1 - pad;
            const float rule_y = std::round(top + row_h / 2.0f);
            if (rule_x1 > rule_x0) {
                builder.AddRect(rule_x0, rule_y, rule_x1,
                                rule_y + std::max(1.0f, std::round(em / 16.0f)));
            }
        }
        emit(c_header, s);
    }
    if (has_selection) {
        const u32 s = builder.VertexCount();
        add_row(state.selected);
        emit(c_sel, s);
    }

    // What the selected row is for, cut to fit on one line.
    if (has_description) {
        std::string text = state.description;
        const float room = content_w - 2.0f * pad;
        while (text.size() > 4 && OverlayBuilder::Measure(text, small_scale * 1.1f) > room) {
            text.resize(text.size() - 4);
            text += "...";
        }
        const u32 s = builder.VertexCount();
        builder.AddText(content_x0 + pad, description_y, text, small_scale * 1.1f);
        emit(c_title, s);
    }

    // Footer hint.
    if (!state.hint.empty()) {
        const u32 s = builder.VertexCount();
        builder.AddText(content_x0 + pad, footer_y, state.hint, small_scale * 1.05f);
        emit(c_footer, s);
    }

    for (int i = 0; i < n; ++i) {
        if (!state.items[i].is_header) {
            const float top = rows_top + static_cast<float>(i) * row_h;
            hits.push_back({content_x0 / w, top / h, panel_x1 / w, (top + row_h) / h, 0, i});
        }
    }
    VideoCore::SetOverlayHitMap(std::move(hits));

    if (batches.empty()) {
        return {};
    }

    if (verts.empty()) {
        return {};
    }
    OverlayMesh overlay;
    overlay.verts = std::move(verts);
    overlay.batches = std::move(batches);
    return overlay;
}


} // namespace VideoCore
