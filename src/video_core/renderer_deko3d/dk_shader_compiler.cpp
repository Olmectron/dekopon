// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf(palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdio>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <cstdlib>
#include <mutex>
#include "common/deko3d_name.h"
#include "common/logging/log.h"
#include "video_core/renderer_deko3d/dk_shader_compiler.h"
#include "video_core/renderer_deko3d/uam_bridge.h"

namespace Deko3D::ShaderCompiler {
namespace {

int StageToUam(Stage stage) {
    switch (stage) {
    case Stage::Vertex:
        return UamStage_Vertex;
    case Stage::Geometry:
        return UamStage_Geometry;
    case Stage::Fragment:
        return UamStage_Fragment;
    case Stage::Compute:
        return UamStage_Compute;
    }
    return UamStage_Vertex;
}

// uam is mesa 19.0's single threaded standalone compiler.
std::mutex s_compile_mutex;

// The disk cache (SetDiskCache): file name -> DKSH. Guarded by s_compile_mutex.
std::string s_cache_dir;
std::unordered_map<std::string, std::vector<u8>> s_cache;

char StageLetter(Stage stage) {
    switch (stage) {
    case Stage::Vertex:
        return 'v';
    case Stage::Geometry:
        return 'g';
    case Stage::Fragment:
        return 'f';
    case Stage::Compute:
        return 'c';
    }
    return 'x';
}

// <stage>_<FNV-1a 64 of the source>: the same names 3ds-nx's dkgl gives its shaders.
std::string CacheName(Stage stage, std::string_view source) {
    u64 hash = 0xcbf29ce484222325ull;
    for (const char c : source) {
        hash = (hash ^ static_cast<u8>(c)) * 0x100000001b3ull;
    }
    char name[32];
    std::snprintf(name, sizeof(name), "%c_%016llx", StageLetter(stage),
                  static_cast<unsigned long long>(hash));
    return name;
}

bool ReadFile(const std::string& path, std::vector<u8>& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::rewind(f);
    bool ok = size > 0;
    if (ok) {
        out.resize(static_cast<std::size_t>(size));
        ok = std::fread(out.data(), 1, out.size(), f) == out.size();
    }
    std::fclose(f);
    return ok;
}

void WriteFile(const std::string& path, const void* data, std::size_t size) {
    if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(data, 1, size, f);
        std::fclose(f);
    }
}

} // namespace

void SetDiskCache(const std::string& directory) {
    std::lock_guard guard(s_compile_mutex);
    s_cache.clear();
    s_cache_dir = directory;
    if (s_cache_dir.empty()) {
        return;
    }
    if (s_cache_dir.back() != '/') {
        s_cache_dir += '/';
    }
    // mkdir -p
    for (std::size_t i = s_cache_dir.find('/', s_cache_dir.find(':') + 2); i != std::string::npos;
         i = s_cache_dir.find('/', i + 1)) {
        mkdir(s_cache_dir.substr(0, i).c_str(), 0777);
    }
    const auto start = std::chrono::steady_clock::now();
    if (DIR* dir = opendir(s_cache_dir.c_str())) {
        while (const dirent* entry = readdir(dir)) {
            const std::string file = entry->d_name;
            if (file.size() < 6 || file.compare(file.size() - 5, 5, ".dksh") != 0) {
                continue;
            }
            std::vector<u8> blob;
            if (ReadFile(s_cache_dir + file, blob)) {
                s_cache.emplace(file.substr(0, file.size() - 5), std::move(blob));
            }
        }
        closedir(dir);
    }
    LOG_INFO(Render, "deko3d: {} shaders from {} in {} ms", s_cache.size(), s_cache_dir,
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - start)
                 .count());
}

std::optional<std::vector<u8>> CompileShader(Stage stage, std::string_view source,
                                             std::string_view name) {
    const std::string full_source{source};
    const std::string cache_name = CacheName(stage, source);
    {
        std::lock_guard guard(s_compile_mutex);
        if (const auto it = s_cache.find(cache_name); it != s_cache.end()) {
            return it->second;
        }
    }

    const auto start = std::chrono::steady_clock::now();

    size_t dksh_size = 0;
    char* log = nullptr;
    void* dksh = nullptr;
    {
        std::lock_guard guard(s_compile_mutex);
        dksh = UamCompileGlsl(full_source.c_str(), StageToUam(stage), &dksh_size, &log);
    }

    const bool have_log = log != nullptr && log[0] != '\0';
    if (!dksh) {
        LOG_ERROR(Render, DEKO3D_NAME ": uam rejected '{}':\n{}", name,
                  have_log ? log : "(no diagnostics)");
        std::free(log);
        // Left for tools/hybrid/dk_shaders.py, which builds it with the PC's uam for next time.
        std::lock_guard guard(s_compile_mutex);
        if (!s_cache_dir.empty()) {
            WriteFile(s_cache_dir + cache_name + ".glsl", full_source.data(), full_source.size());
        }
        return std::nullopt;
    }

    if (have_log) {
        LOG_WARNING(Render, DEKO3D_NAME ": uam warnings for '{}':\n{}", name, log);
    }
    std::free(log);

    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    LOG_DEBUG(Render, DEKO3D_NAME ": compiled '{}' to {} bytes of DKSH in {} ms", name, dksh_size, ms);

    const auto* bytes = static_cast<const u8*>(dksh);
    std::vector<u8> blob(bytes, bytes + dksh_size);
    std::free(dksh);
    {
        std::lock_guard guard(s_compile_mutex);
        if (!s_cache_dir.empty()) {
            WriteFile(s_cache_dir + cache_name + ".dksh", blob.data(), blob.size());
            s_cache.emplace(cache_name, blob);
        }
    }
    return blob;
}

} // namespace Deko3D::ShaderCompiler
