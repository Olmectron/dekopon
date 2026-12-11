// The texts of the shaders that don't depend on what a game draws, and the changes this port makes to shadergen's GLSL: here so that
// gl_backend.cpp and tools/switch/fixed_shaders.cpp (a program for the PC) write the same bytes. With the deko3d build nothing is compiled
// on the console: a shader is found by the hash of its text among the ones the PC compiled (dkgl.cpp, tools/switch/dk_shaders.py), so a
// change of one character here is another shader.
#pragma once
#include <string>

namespace shader_text {
// the GLSL shadergen writes for GX2, as GL wants it
inline std::string for_gl(std::string s, bool fragment, bool gl45) {
    if (!gl45) {
        const size_t v = s.find("#version 450");
        if (v != std::string::npos) s.replace(v, 12, "#version 430");
    }
    if (fragment) {
        const std::string from = "layout(binding = 0, std140) uniform Uni";
        const size_t u = s.find(from);
        if (u != std::string::npos) s.replace(u, from.size(), "layout(binding = 1, std140) uniform Uni");
    }
    return s;
}

// the pass-through vertex shader's position: y as the PICA has it (GX2's window goes down), and depth from 0..w to GL's -w..w.
// False: the line isn't there (shadergen changed).
// The PICA clips a vertex by its own z (-w to 0) and then clamps the depth it makes of it (z / w * scale + offset) to 0..1, each pixel's
// (raster.cpp does the same); GL clips by the depth made. Holding a vertex's depth in range instead is wrong for a triangle that crosses
// the range: tried for a day, a plane one game draws past the far end showed through its ground in stripes (console, 2026-12-05).
inline bool passthrough_position(std::string &s) {
    const std::string from = "gl_Position = vec4(aPos.x, -aPos.y, aPos.z * uDraw.x + uDraw.y * aPos.w, aPos.w);";
    const size_t p = s.find(from);
    if (p == std::string::npos) return false;
    s.replace(p, from.size(), "gl_Position = vec4(aPos.x, aPos.y, 2.0 * (aPos.z * uDraw.x + uDraw.y * aPos.w) - aPos.w, aPos.w);");
    return true;
}

// a vertex stage as a separable program: GL wants gl_PerVertex declared for that
inline std::string separable_vs(std::string s) {
    const size_t nl = s.find('\n');
    if (nl != std::string::npos) s.insert(nl + 1, "out gl_PerVertex { vec4 gl_Position; };\n");
    return s;
}

inline const char *const present_vs = R"(#version 430
layout(location = 0) out vec2 vUv;
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    vUv = vec2((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5);  // (0, 0) the screen's top left
    gl_Position = vec4(p, 0.0, 1.0);
}
)";
inline const char *const present_fs_gpu = R"(#version 430
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 FragColor;
layout(binding = 0) uniform sampler2D uTex;
// out_w, out_h, flip, screen width (lines shown); the image's scale; the pixel and the line the screen starts at in the image
layout(std140, binding = 2) uniform Present { ivec4 uP; int uS; int uX; int uL; };
void main() {
    float fx = vUv.x * float(uP.w) + float(uL), fy = vUv.y * 240.0;  // the screen's pixel, in fractions (a line shows 240 pixels)
    float col = float(uX + 240) - fy;
    float y = uP.z != 0 ? float(uP.y) - fx : fx;
    float row = float(uP.y) - y;
    ivec2 t = clamp(ivec2(vec2(col, row) * float(uS)), ivec2(0), ivec2(uP.x, uP.y) * uS - 1);
    FragColor = vec4(texelFetch(uTex, t, 0).rgb, 1.0);
}
)";
inline const char *const present_fs_cpu = R"(#version 430
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 FragColor;
layout(binding = 0) uniform sampler2D uTex;
layout(std140, binding = 2) uniform Present { ivec4 uP; int uS; };  // width, 240
void main() {
    ivec2 p = clamp(ivec2(vUv * vec2(uP.xy)), ivec2(0), uP.xy - 1);
    FragColor = vec4(texelFetch(uTex, p, 0).rgb, 1.0);
}
)";
// the frontend's menu and frame rate: a 1280x720 picture
inline const char *const overlay_fs = R"(#version 430
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 FragColor;
layout(binding = 0) uniform sampler2D uTex;
void main() { FragColor = texelFetch(uTex, clamp(ivec2(vUv * vec2(1280.0, 720.0)), ivec2(0), ivec2(1279, 719)), 0); }
)";
// a D24S8 depth target as the RGBA8 texture its memory reads as (depth_colour_update): the depth's three bytes, then the stencil
inline const char *const depth_colour_fs = R"(#version 430
layout(location = 0) out vec4 FragColor;
layout(binding = 0) uniform sampler2D uDepth;
void main() {
    // (from 2^23 up a float is a whole number already, and adding 0.5 would round it up to the next even one: 0xffffff to 0x1000000,
    // whose three bytes are 0, the far plane read as the near one)
    float f = texelFetch(uDepth, ivec2(gl_FragCoord.xy), 0).r * 16777215.0;
    uint d = f < 8388608.0 ? uint(f + 0.5) : min(uint(f), 16777215u);
    FragColor = vec4(0.0, float((d >> 16) & 255u), float((d >> 8) & 255u), float(d & 255u)) / 255.0;
}
)";
inline const char *const stencil_colour_fs = R"(#version 430
layout(location = 0) out vec4 FragColor;
layout(binding = 0) uniform usampler2D uStencil;
void main() { FragColor = vec4(float(texelFetch(uStencil, ivec2(gl_FragCoord.xy), 0).r) / 255.0, 0.0, 0.0, 0.0); }
)";
// A colour target's pixels from another target's over the same memory (gl_backend.cpp's alias_blit): a pixel of the destination is in an
// 8x8 tile of memory, counted from the source's start; the source has that tile at another place when its width differs. Both are
// drawn S times their size. uA: the source's tiles a row, its height, its tiles in all, S; uB: the destination's tiles a row, its
// height, its first tile's number in the source (negative: it starts before the source).
inline const char *const alias_fs = R"(#version 430
layout(location = 0) out vec4 FragColor;
layout(binding = 0) uniform sampler2D uSrc;
layout(std140, binding = 2) uniform Alias { ivec4 uA; ivec4 uB; };
void main() {
    ivec2 f = ivec2(gl_FragCoord.xy);
    ivec2 px = f / uA.w, sub = f - px * uA.w;
    int ym = uB.y - 1 - px.y;  // the pixel's row in memory (the texture's rows go up)
    int tile = (ym >> 3) * uB.x + (px.x >> 3) + uB.z;
    if (tile < 0 || tile >= uA.z) discard;
    int ty = tile / uA.x, tx = tile - ty * uA.x;
    ivec2 sp = ivec2(tx * 8 + (px.x & 7), uA.y - 1 - (ty * 8 + (ym & 7)));
    FragColor = texelFetch(uSrc, sp * uA.w + sub, 0);
}
)";
// dkgl.cpp's own (deko3d): a depth and stencil image filled by draws, since nothing else reaches one there. The depth from another
// depth image, or from a colour image holding the same as bytes (uMode.x); the stencil a bit at a time (uMode.y), a fragment discarded
// where the bit is clear. uScale: source texels a destination pixel.
inline const char *const zdepth_fs = R"(#version 430
layout(binding = 0) uniform sampler2D uSrc;
layout(std140, binding = 3) uniform ZBlit { vec4 uScale; ivec4 uMode; };
void main() {
    vec4 t = texelFetch(uSrc, ivec2(gl_FragCoord.xy * uScale.xy), 0);
    if (uMode.x != 0) {
        vec3 b = floor(t.gba * 255.0 + 0.5);
        gl_FragDepth = (b.x * 65536.0 + b.y * 256.0 + b.z) / 16777215.0;
    } else {
        gl_FragDepth = t.r;
    }
}
)";
inline const char *const zstencil_bytes_fs = R"(#version 430
layout(binding = 0) uniform sampler2D uSrc;
layout(std140, binding = 3) uniform ZBlit { vec4 uScale; ivec4 uMode; };
void main() {
    uint s = uint(texelFetch(uSrc, ivec2(gl_FragCoord.xy * uScale.xy), 0).r * 255.0 + 0.5);
    if ((s & uint(uMode.y)) == 0u) discard;
}
)";
inline const char *const zstencil_fs = R"(#version 430
layout(binding = 0) uniform usampler2D uSrc;
layout(std140, binding = 3) uniform ZBlit { vec4 uScale; ivec4 uMode; };
void main() {
    uint s = texelFetch(uSrc, ivec2(gl_FragCoord.xy * uScale.xy), 0).r;
    if ((s & uint(uMode.y)) == 0u) discard;
}
)";
}  // namespace shader_text
