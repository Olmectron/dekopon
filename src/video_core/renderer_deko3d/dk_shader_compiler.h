// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf(palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "common/common_types.h"

namespace Deko3D::ShaderCompiler {

enum class Stage {
    Vertex,
    Geometry,
    Fragment,
    Compute,
};

// Where compiled shaders are kept between runs (a folder per game, made if missing), and every
// one already there read in now, before the game draws: a shader built once is not built again,
// so the stutter of building it happens on a game's first run only, as in the 3ds-nx ports.
// The folder can be filled ahead of time on a PC as well (tools/hybrid/dk_shaders.py compiles
// the .glsl a run leaves for the shaders uam couldn't build). Empty: no disk cache.
void SetDiskCache(const std::string& directory);

// Runs complete GLSL through uam and returns the resulting DKSH blob (or the disk cache's).
[[nodiscard]] std::optional<std::vector<u8>> CompileShader(Stage stage, std::string_view source,
                                                           std::string_view name);

} // namespace Deko3D::ShaderCompiler
