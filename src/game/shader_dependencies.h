#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "core/common.h"

namespace rs {

struct ShaderDependencyFiles {
    std::vector<std::filesystem::path> shader_files;
    std::vector<std::filesystem::path> texture_files;
    size_t preset_count = 0;
};

bool ResolvePresetShaderDependencies(
    const std::filesystem::path& presets_root,
    const std::filesystem::path& reshade_shaders_root,
    ShaderDependencyFiles* result,
    std::string* error = nullptr);

bool BuildShaderPackManifestFromDirectory(
    const std::filesystem::path& root,
    std::string_view kind,
    Json* manifest,
    std::string* error = nullptr);

}  // namespace rs
