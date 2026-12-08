#include "core/common.h"

#include <bcrypt.h>
#include <shlobj.h>
#include <winver.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <set>
#include <sstream>

namespace rs {
namespace {

constexpr const wchar_t kMainExecutableName[] = L"ReShade Launcher Build.exe";

std::string Trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

XXMIModuleDefinition MakeXXMIModule(std::string module, std::string name_key,
                                    std::vector<std::wstring> game_exe_names,
                                    std::vector<std::wstring> process_exe_names,
                                    std::vector<std::wstring> process_exe_rel_paths,
                                    std::vector<std::wstring> required_game_directories,
                                    std::vector<std::wstring> launcher_exe_names,
                                    std::vector<std::wstring> launcher_folder_names,
                                    std::wstring launch_args,
                                    std::wstring direct_launch_args,
                                    int process_timeout) {
    XXMIModuleDefinition result;
    result.module = std::move(module);
    result.name_key = std::move(name_key);
    result.game_exe_names = std::move(game_exe_names);
    result.process_exe_names = std::move(process_exe_names);
    result.process_exe_rel_paths = std::move(process_exe_rel_paths);
    result.required_game_directories = std::move(required_game_directories);
    result.launcher_exe_names = std::move(launcher_exe_names);
    result.launcher_folder_names = std::move(launcher_folder_names);
    result.launch_args = std::move(launch_args);
    result.direct_launch_args = std::move(direct_launch_args);
    result.process_timeout = process_timeout;
    return result;
}

std::vector<XXMIModuleDefinition> DefaultXXMIModules() {
    return {
        MakeXXMIModule("GIMI", "game_name_xxmi_genshin",
                       {L"GenshinImpact.exe", L"YuanShen.exe"}, {}, {},
                       {L"GenshinImpact_Data"}, {}, {}, L"", L"", 30),
        MakeXXMIModule("HIMI", "game_name_xxmi_bh3", {L"BH3.exe"}, {}, {},
                       {L"BH3_Data"}, {}, {}, L"", L"", 30),
        MakeXXMIModule("SRMI", "game_name_xxmi_starrail", {L"StarRail.exe"},
                       {}, {}, {L"StarRail_Data"}, {}, {}, L"", L"", 30),
        MakeXXMIModule("ZZMI", "game_name_xxmi_zzz",
                       {L"ZenlessZoneZero.exe", L"ZenlessZoneZeroBeta.exe"}, {},
                       {}, {L"ZenlessZoneZero_Data"}, {}, {}, L"", L"", 30),
        MakeXXMIModule("WWMI", "game_name_xxmi_wuthering",
                       {L"Wuthering Waves.exe"},
                       {L"Client-Win64-Shipping.exe"},
                       {L"Client/Binaries/Win64"}, {L"Client", L"Engine"},
                       {L"Wuthering Waves.exe"}, {}, L"-dx11", L"-dx11", 30),
        MakeXXMIModule("EFMI", "game_name_xxmi_endfield", {L"Endfield.exe"}, {},
                       {}, {L"Endfield_Data"},
                       {L"Launcher.exe", L"Games.exe"},
                       {L"GRYPHLINK", L"Hypergryph Launcher"}, L"",
                       L"-force-d3d11", 60),
    };
}

std::vector<GamePresetDefinition> DefaultGamePresets() {
    return {
        {"yuanshen_cn", "game_name_xxmi_yuanshen", "GIMI",
         {L"YuanShen.exe"}, {L"YuanShen.exe"}, {}, L"", 0},
        {"genshin_global", "game_name_xxmi_genshin", "GIMI",
         {L"GenshinImpact.exe"}, {L"GenshinImpact.exe"}, {}, L"", 0},
        {"bh3", "game_name_xxmi_bh3", "HIMI", {L"BH3.exe"}, {L"BH3.exe"}, {},
         L"", 0},
        {"starrail", "game_name_xxmi_starrail", "SRMI", {L"StarRail.exe"},
         {L"StarRail.exe"}, {}, L"", 0},
        {"zenless", "game_name_xxmi_zzz", "ZZMI",
         {L"ZenlessZoneZero.exe", L"ZenlessZoneZeroBeta.exe"},
         {L"ZenlessZoneZero.exe", L"ZenlessZoneZeroBeta.exe"}, {}, L"", 0},
        {"wuthering", "game_name_xxmi_wuthering", "WWMI",
         {L"Wuthering Waves.exe"}, {L"Client-Win64-Shipping.exe"}, {}, L"",
         0},
        {"endfield", "game_name_xxmi_endfield", "EFMI", {L"Endfield.exe"},
         {L"Endfield.exe"}, {}, L"", 0},
        {"azurpromilia", "game_name_azurpromilia", "AZUR",
         {L"AzurPromilia.exe"}, {L"AzurPromilia.exe"},
         {L"AzurPromilia_Data"}, L"-start=azurpromilia_launcher", 30},
    };
}

std::filesystem::path CanonicalPath(const std::filesystem::path& path) {
    std::error_code ec;
    const auto result = std::filesystem::weakly_canonical(path, ec);
    return ec ? path.lexically_normal() : result;
}

bool FileNameMatches(std::wstring_view candidate,
                     const std::vector<std::wstring>& names) {
    for (const auto& name : names) {
        if (_wcsicmp(std::wstring(candidate).c_str(), name.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

std::filesystem::path FindUpwardFile(const std::filesystem::path& start,
                                     std::wstring_view name, int max_levels) {
    auto current = CanonicalPath(start);
    for (int level = 0; level <= max_levels && !current.empty(); ++level) {
        const auto candidate = current / name;
        if (FileExists(candidate)) return candidate;
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    return {};
}

std::filesystem::path XXMIRootFromExe(const std::filesystem::path& xxmi_exe) {
    if (xxmi_exe.empty()) return {};
    auto current = CanonicalPath(xxmi_exe.parent_path());
    for (int depth = 0; depth < 6 && !current.empty(); ++depth) {
        if (FileExists(current / L"XXMI Launcher Config.json") ||
            DirectoryExists(current / L"Resources")) {
            return current;
        }
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    return CanonicalPath(xxmi_exe.parent_path().parent_path().parent_path());
}

std::filesystem::path KnownFolderPath(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &raw))) {
        return {};
    }
    std::filesystem::path result(raw);
    CoTaskMemFree(raw);
    return result;
}

}  // namespace

std::string WideToUtf8(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring Utf8ToWide(std::string_view value) {
    if (value.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), size);
    return result;
}

std::wstring ToLower(std::wstring_view value) {
    std::wstring result(value);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return result;
}

std::string ToLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(tolower(c)); });
    return value;
}

bool EndsWithInsensitive(std::wstring_view value, std::wstring_view suffix) {
    if (suffix.size() > value.size()) {
        return false;
    }
    return _wcsnicmp(value.data() + value.size() - suffix.size(), suffix.data(),
                     suffix.size()) == 0;
}

bool FileExists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

bool DirectoryExists(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec);
}

std::optional<std::string> ReadUtf8(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::nullopt;
    }
    std::ostringstream stream;
    stream << input.rdbuf();
    return stream.str();
}

bool WriteUtf8Atomic(const std::filesystem::path& path, std::string_view contents) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    const auto temp = path.wstring() + L".tmp";
    {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output) {
            return false;
        }
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.flush();
        if (!output) {
            return false;
        }
    }
    if (!MoveFileExW(temp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temp.c_str());
        return false;
    }
    return true;
}

std::optional<Json> ReadJson(const std::filesystem::path& path) {
    const auto contents = ReadUtf8(path);
    if (!contents) {
        return std::nullopt;
    }
    try {
        return Json::parse(*contents);
    } catch (...) {
        return std::nullopt;
    }
}

bool WriteJsonAtomic(const std::filesystem::path& path, const Json& value) {
    return WriteUtf8Atomic(path, value.dump(4));
}

namespace {

std::vector<std::wstring> ReadWideArray(
    const Json& object, const char* key,
    const std::vector<std::wstring>& fallback) {
    if (!object.contains(key) || !object[key].is_array()) return fallback;
    std::vector<std::wstring> result;
    for (const auto& value : object[key]) {
        if (value.is_string()) result.push_back(Utf8ToWide(value.get<std::string>()));
    }
    return result;
}

std::wstring ExpandEnvironment(std::wstring value) {
    if (value.empty()) return value;
    DWORD size = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
    if (size == 0) return value;
    std::wstring expanded(size, L'\0');
    if (ExpandEnvironmentStringsW(value.c_str(), expanded.data(), size) == 0) {
        return value;
    }
    while (!expanded.empty() && expanded.back() == L'\0') expanded.pop_back();
    return expanded;
}

std::optional<std::filesystem::path> ReadXXMIConfigPath(
    const std::filesystem::path& xxmi_root, std::string_view module,
    const char* key) {
    const auto config = ReadJson(xxmi_root / L"XXMI Launcher Config.json");
    if (!config || !config->contains("Importers") ||
        !(*config)["Importers"].is_object()) {
        return std::nullopt;
    }
    const auto& importers = (*config)["Importers"];
    const auto module_it = importers.find(std::string(module));
    if (module_it == importers.end() || !module_it->is_object() ||
        !module_it->contains("Importer") ||
        !(*module_it)["Importer"].is_object()) {
        return std::nullopt;
    }
    const auto& importer = (*module_it)["Importer"];
    if (!importer.contains(key) || !importer[key].is_string()) {
        return std::nullopt;
    }
    std::wstring value = Utf8ToWide(importer[key].get<std::string>());
    if (value.empty()) return std::nullopt;
    value = ExpandEnvironment(std::move(value));
    std::filesystem::path result(value);
    if (result.is_relative()) result = xxmi_root / result;
    return CanonicalPath(result);
}

bool LooksLikeLauncherFolderName(std::wstring_view value) {
    const auto lower = ToLower(value);
    return lower.find(L"gryphlink") != std::wstring::npos ||
           lower.find(L"hypergryph") != std::wstring::npos;
}

std::filesystem::path FindFileInSubtree(
    const std::filesystem::path& root, std::wstring_view name, int max_depth) {
    if (!DirectoryExists(root) || max_depth < 0) return {};
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(
             root, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (it.depth() > max_depth) {
            it.disable_recursion_pending();
            continue;
        }
        const auto attributes = GetFileAttributesW(it->path().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && _wcsicmp(it->path().filename().c_str(),
                                                 std::wstring(name).c_str()) == 0) {
            return CanonicalPath(it->path());
        }
    }
    return {};
}

}  // namespace

namespace {

std::filesystem::path FindEFMILauncher(
    const XXMIModuleDefinition& module, const std::filesystem::path& game_root,
    const std::filesystem::path& xxmi_exe) {
    std::vector<std::filesystem::path> folders;
    const auto xxmi_root = XXMIRootFromExe(xxmi_exe);
    if (!xxmi_root.empty()) {
        if (auto configured = ReadXXMIConfigPath(xxmi_root, module.module,
                                                  "launcher_folder")) {
            folders.push_back(*configured);
        }
    }

    auto current = CanonicalPath(game_root);
    for (int depth = 0; depth < 5 && !current.empty(); ++depth) {
        if (LooksLikeLauncherFolderName(current.filename().wstring())) {
            folders.push_back(current);
        }
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }

    for (const auto base : {KnownFolderPath(FOLDERID_ProgramFiles),
                            KnownFolderPath(FOLDERID_ProgramFilesX86)}) {
        if (base.empty()) continue;
        for (const auto name : module.launcher_folder_names) {
            const auto folder = base / name;
            if (DirectoryExists(folder)) folders.push_back(folder);
        }
    }

    std::set<std::filesystem::path> visited;
    for (const auto& raw_folder : folders) {
        const auto folder = CanonicalPath(raw_folder);
        if (folder.empty() || !visited.insert(folder).second) continue;

        const auto direct = folder / L"Launcher.exe";
        if (FileExists(direct)) return direct;

        std::vector<std::filesystem::path> versioned;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(
                 folder, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (ec) break;
            if (!entry.is_directory(ec)) continue;
            versioned.push_back(entry.path());
        }
        std::sort(versioned.begin(), versioned.end(),
                  [](const auto& left, const auto& right) {
                      return _wcsicmp(left.filename().c_str(), right.filename().c_str()) > 0;
                  });
        for (const auto& version_folder : versioned) {
            const auto version_launcher = version_folder / L"Launcher.exe";
            if (FileExists(version_launcher)) return version_launcher;
            const auto games = version_folder / L"Games.exe";
            if (FileExists(games)) return games;
        }
    }
    return {};
}

std::wstring DetectWuWaResourceTier(const std::filesystem::path& game_root) {
    const auto content = game_root / L"Client" / L"Content";
    std::vector<std::wstring> found;
    for (const wchar_t* tier : {L"UHD", L"HD", L"SD"}) {
        if (DirectoryExists(content / tier)) found.emplace_back(tier);
    }
    if (found.size() == 1) return ToLower(found.front());
    if (found.size() > 1) return L"hd";
    return {};
}

bool PathsEqual(const std::filesystem::path& left,
                const std::filesystem::path& right) {
    return _wcsicmp(CanonicalPath(left).wstring().c_str(),
                    CanonicalPath(right).wstring().c_str()) == 0;
}

}  // namespace

std::vector<XXMIModuleDefinition> LoadXXMIModules(
    const std::filesystem::path& version_file) {
    auto modules = DefaultXXMIModules();
    const auto document = ReadJson(version_file);
    if (!document || !document->contains("xxmi_modules") ||
        !(*document)["xxmi_modules"].is_array()) {
        return modules;
    }

    for (const auto& item : (*document)["xxmi_modules"]) {
        if (!item.is_object() || !item.contains("module") ||
            !item["module"].is_string()) {
            continue;
        }
        const std::string module_name = item["module"].get<std::string>();
        auto it = std::find_if(modules.begin(), modules.end(), [&](const auto& value) {
            return value.module == module_name;
        });
        if (it == modules.end()) {
            XXMIModuleDefinition definition;
            definition.module = module_name;
            modules.push_back(std::move(definition));
            it = std::prev(modules.end());
        }
        if (item.contains("name_key") && item["name_key"].is_string()) {
            it->name_key = item["name_key"].get<std::string>();
        }
        it->game_exe_names = ReadWideArray(item, "game_exe_names", it->game_exe_names);
        it->process_exe_names =
            ReadWideArray(item, "process_exe_names", it->process_exe_names);
        it->process_exe_rel_paths =
            ReadWideArray(item, "process_exe_rel_paths", it->process_exe_rel_paths);
        it->required_game_directories =
            ReadWideArray(item, "required_game_directories",
                          it->required_game_directories);
        it->launcher_exe_names =
            ReadWideArray(item, "launcher_exe_names", it->launcher_exe_names);
        it->launcher_folder_names =
            ReadWideArray(item, "launcher_folder_names", it->launcher_folder_names);
        if (item.contains("launch_args") && item["launch_args"].is_string()) {
            it->launch_args = Utf8ToWide(item["launch_args"].get<std::string>());
        }
        if (item.contains("direct_launch_args") &&
            item["direct_launch_args"].is_string()) {
            it->direct_launch_args =
                Utf8ToWide(item["direct_launch_args"].get<std::string>());
        }
        if (item.contains("process_timeout") &&
            item["process_timeout"].is_number_integer()) {
            it->process_timeout = std::clamp(item["process_timeout"].get<int>(), 1, 300);
        }
    }
    return modules;
}

std::vector<GamePresetDefinition> LoadGamePresets(
    const std::filesystem::path& version_file) {
    auto presets = DefaultGamePresets();
    const auto document = ReadJson(version_file);
    if (!document || !document->contains("game_presets") ||
        !(*document)["game_presets"].is_array()) {
        return presets;
    }

    for (const auto& item : (*document)["game_presets"]) {
        if (!item.is_object() || !item.contains("id") || !item["id"].is_string()) {
            continue;
        }
        const std::string id = item["id"].get<std::string>();
        auto it = std::find_if(presets.begin(), presets.end(), [&](const auto& value) {
            return value.id == id;
        });
        if (it == presets.end()) {
            presets.push_back(GamePresetDefinition{});
            it = std::prev(presets.end());
            it->id = id;
        }
        if (item.contains("name_key") && item["name_key"].is_string()) {
            it->name_key = item["name_key"].get<std::string>();
        }
        if (item.contains("module") && item["module"].is_string()) {
            it->module = item["module"].get<std::string>();
        }
        it->game_exe_names =
            ReadWideArray(item, "game_exe_names", it->game_exe_names);
        it->candidate_exe_names = ReadWideArray(
            item, "candidate_exe_names",
            it->candidate_exe_names.empty() ? it->game_exe_names
                                            : it->candidate_exe_names);
        it->required_game_directories = ReadWideArray(
            item, "required_game_directories", it->required_game_directories);
        if (item.contains("launch_args") && item["launch_args"].is_string()) {
            it->launch_args = Utf8ToWide(item["launch_args"].get<std::string>());
        }
        if (item.contains("process_timeout") &&
            item["process_timeout"].is_number_integer()) {
            it->process_timeout =
                std::clamp(item["process_timeout"].get<int>(), 0, 300);
        }
    }
    return presets;
}

std::optional<XXMIModuleDefinition> FindXXMIModuleDefinition(
    const std::vector<XXMIModuleDefinition>& modules,
    std::wstring_view exe_name) {
    const std::filesystem::path path(exe_name);
    const std::wstring filename = path.filename().wstring();
    for (const auto& module : modules) {
        if (FileNameMatches(filename, module.game_exe_names) ||
            FileNameMatches(filename, module.process_exe_names)) {
            return module;
        }
    }
    return std::nullopt;
}

std::optional<XXMIProgramInfo> ResolveXXMIPrograms(
    const std::vector<XXMIModuleDefinition>& modules,
    const std::filesystem::path& selected_exe,
    const std::filesystem::path& xxmi_exe) {
    if (selected_exe.empty()) return std::nullopt;
    const auto selected = CanonicalPath(selected_exe);
    auto definition = FindXXMIModuleDefinition(modules, selected.filename().wstring());
    if (!definition) {
        const auto efmi = std::find_if(modules.begin(), modules.end(), [](const auto& value) {
            return value.module == "EFMI";
        });
        if (efmi != modules.end() &&
            FileNameMatches(selected.filename().wstring(), efmi->launcher_exe_names)) {
            definition = *efmi;
        }
    }
    if (!definition) return std::nullopt;

    XXMIProgramInfo info;
    info.module = definition->module;
    info.process_timeout = definition->process_timeout;

    if (definition->module == "WWMI") {
        const auto wrapper = FindUpwardFile(selected.parent_path(),
                                            L"Wuthering Waves.exe", 5);
        const auto game_root = wrapper.empty() ? selected.parent_path()
                                               : wrapper.parent_path();
        info.game_root = CanonicalPath(game_root);
        if (FileNameMatches(selected.filename().wstring(),
                            definition->game_exe_names)) {
            info.launch_program = selected;
            for (const auto& relative : definition->process_exe_rel_paths) {
                for (const auto& target_name : definition->process_exe_names) {
                    const auto candidate = info.game_root / relative / target_name;
                    if (FileExists(candidate)) {
                        info.target_program = CanonicalPath(candidate);
                        break;
                    }
                }
                if (!info.target_program.empty()) break;
            }
        } else {
            info.target_program = selected;
            info.launch_program = FileExists(wrapper) ? wrapper : info.target_program;
        }
        const bool selected_is_wrapper =
            FileNameMatches(selected.filename().wstring(), definition->game_exe_names);
        if (info.target_program.empty() && selected_is_wrapper) return std::nullopt;
        if (info.target_program.empty()) info.target_program = selected;
        if (info.launch_program.empty()) info.launch_program = info.target_program;
        info.launch_args = definition->launch_args;
        const auto tier = DetectWuWaResourceTier(info.game_root);
        if (!tier.empty() &&
            info.launch_args.find(L"-krqlv") == std::wstring::npos) {
            if (!info.launch_args.empty()) info.launch_args += L" ";
            info.launch_args += L"-krqlv=" + tier;
        }
    } else if (definition->module == "EFMI") {
        if (FileNameMatches(selected.filename().wstring(),
                            definition->game_exe_names)) {
            info.target_program = selected;
        } else {
            const auto root = XXMIRootFromExe(xxmi_exe);
            if (auto configured = ReadXXMIConfigPath(root, definition->module,
                                                      "game_folder")) {
                auto candidate = *configured;
                if (!FileExists(candidate) && DirectoryExists(candidate)) {
                    candidate /= L"Endfield.exe";
                }
                if (FileExists(candidate)) info.target_program = candidate;
            }
            if (info.target_program.empty()) {
                info.target_program = FindFileInSubtree(selected.parent_path(),
                                                        L"Endfield.exe", 5);
            }
        }
        if (!FileExists(info.target_program)) return std::nullopt;
        info.target_program = CanonicalPath(info.target_program);
        info.game_root = info.target_program.parent_path();
        info.launch_program = FindEFMILauncher(*definition, info.game_root, xxmi_exe);
        if (info.launch_program.empty()) info.launch_program = info.target_program;
        info.launch_args = PathsEqual(info.launch_program, info.target_program)
                               ? definition->direct_launch_args
                               : definition->launch_args;
    } else {
        info.game_root = selected.parent_path();
        info.launch_program = selected;
        info.target_program = selected;
        info.launch_args = definition->launch_args;
    }

    if (!FileExists(info.target_program) || !FileExists(info.launch_program)) {
        return std::nullopt;
    }
    info.game_root = CanonicalPath(info.game_root);
    info.launch_program = CanonicalPath(info.launch_program);
    info.target_program = CanonicalPath(info.target_program);
    return info;
}

XXMIModuleDefinition BuildGamePresetModule(
    const GamePresetDefinition& preset,
    const std::vector<XXMIModuleDefinition>& modules) {
    auto it = std::find_if(modules.begin(), modules.end(), [&](const auto& value) {
        return value.module == preset.module;
    });
    XXMIModuleDefinition definition;
    if (it != modules.end()) definition = *it;
    definition.module = preset.module;
    definition.name_key = preset.name_key;
    if (!preset.game_exe_names.empty()) {
        definition.game_exe_names = preset.game_exe_names;
    }
    if (!preset.required_game_directories.empty()) {
        definition.required_game_directories = preset.required_game_directories;
    }
    if (!preset.launch_args.empty()) {
        definition.launch_args = preset.launch_args;
        if (definition.direct_launch_args.empty()) {
            definition.direct_launch_args = preset.launch_args;
        }
    }
    if (preset.process_timeout > 0) {
        definition.process_timeout = preset.process_timeout;
    }
    return definition;
}

std::optional<GamePresetTarget> ResolveGamePresetTarget(
    const GamePresetDefinition& preset,
    const std::vector<XXMIModuleDefinition>& modules,
    const std::filesystem::path& selected_exe,
    const std::filesystem::path& xxmi_exe) {
    if (selected_exe.empty()) return std::nullopt;
    const auto module = BuildGamePresetModule(preset, modules);
    const auto info = ResolveXXMIPrograms({module}, selected_exe, xxmi_exe);
    if (!info) return std::nullopt;
    if (!FileNameMatches(info->target_program.filename().wstring(),
                         preset.candidate_exe_names)) {
        return std::nullopt;
    }
    for (const auto& directory : module.required_game_directories) {
        if (!DirectoryExists(info->game_root / directory)) return std::nullopt;
    }
    return GamePresetTarget{
        preset.id, info->module, info->game_root, info->launch_program,
        info->target_program, info->launch_args, info->process_timeout};
}

std::string Sha256File(const std::filesystem::path& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD hash_size = 0;
    DWORD result_size = 0;
    DWORD object_size = 0;
    std::string digest;
    std::vector<BYTE> hash_object;
    std::vector<BYTE> hash_bytes;

    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                          reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size),
                          &result_size, 0) < 0) {
        CloseHandle(file);
        return {};
    }
    hash_object.resize(object_size);
    if (BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH,
                          reinterpret_cast<PUCHAR>(&hash_size), sizeof(hash_size),
                          &result_size, 0) < 0) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
        CloseHandle(file);
        return {};
    }
    hash_bytes.resize(hash_size);
    if (BCryptCreateHash(algorithm, &hash, hash_object.data(),
                         static_cast<ULONG>(hash_object.size()), nullptr, 0, 0) < 0) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
        CloseHandle(file);
        return {};
    }

    std::array<BYTE, 64 * 1024> buffer{};
    DWORD read = 0;
    bool ok = true;
    while (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
        if (read == 0) {
            break;
        }
        if (BCryptHashData(hash, buffer.data(), read, 0) < 0) {
            ok = false;
            break;
        }
    }
    if (ok) {
        ok = BCryptFinishHash(hash, hash_bytes.data(), hash_size, 0) >= 0;
    }

    if (ok) {
        static constexpr char hex[] = "0123456789abcdef";
        digest.reserve(hash_bytes.size() * 2);
        for (BYTE byte : hash_bytes) {
            digest.push_back(hex[byte >> 4]);
            digest.push_back(hex[byte & 0x0F]);
        }
    }

    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(file);
    return digest;
}

std::wstring ExecutableVersionString(const std::filesystem::path& path) {
    DWORD ignored = 0;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size == 0) {
        return {};
    }
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) {
        return {};
    }
    VS_FIXEDFILEINFO* info = nullptr;
    UINT info_size = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) ||
        info == nullptr) {
        return {};
    }
    wchar_t buffer[64]{};
    swprintf_s(buffer, L"%u.%u.%u.%u",
               HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
               HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
    return buffer;
}

std::wstring FormatLastError(DWORD error) {
    wchar_t* buffer = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, error, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring result = buffer ? buffer : L"Unknown error";
    if (buffer) {
        LocalFree(buffer);
    }
    while (!result.empty() && (result.back() == L'\r' || result.back() == L'\n')) {
        result.pop_back();
    }
    return result;
}

std::filesystem::path ExecutablePath() {
    std::wstring buffer(32768, L'\0');
    const DWORD length =
        GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(length);
    return buffer;
}

std::filesystem::path ExecutableDirectory() {
    return ExecutablePath().parent_path();
}

Translation::Translation(const std::filesystem::path& root) {
    const auto candidates = {
        root / L"translations.json",
        root / L"_internal" / L"translations.json",
    };
    for (const auto& candidate : candidates) {
        if (auto parsed = ReadJson(candidate)) {
            translations_ = std::move(*parsed);
            break;
        }
    }
    DetectLanguage();
}

void Translation::DetectLanguage() {
    const LANGID lang = GetUserDefaultUILanguage();
    switch (PRIMARYLANGID(lang)) {
        case LANG_CHINESE: {
            const WORD sublang = SUBLANGID(lang);
            language_ = sublang == SUBLANG_CHINESE_TRADITIONAL ||
                                sublang == SUBLANG_CHINESE_HONGKONG ||
                                sublang == SUBLANG_CHINESE_MACAU
                            ? "zh_TW"
                            : "zh_CN";
            break;
        }
        case LANG_ENGLISH: language_ = "en_US"; break;
        case LANG_JAPANESE: language_ = "ja"; break;
        case LANG_KOREAN: language_ = "ko"; break;
        case LANG_FRENCH: language_ = "fr"; break;
        case LANG_GERMAN: language_ = "de"; break;
        case LANG_RUSSIAN: language_ = "ru"; break;
        case LANG_SPANISH: language_ = "es"; break;
        case LANG_PORTUGUESE: language_ = "pt"; break;
        default: language_ = "en_US"; break;
    }
    if (!translations_.contains(language_)) {
        language_ = translations_.contains("en_US") ? "en_US" : "zh_CN";
    }
}

std::string Translation::Get(std::string_view key, std::string_view fallback) const {
    auto lookup = [&](const char* language) -> std::optional<std::string> {
        if (!translations_.contains(language)) {
            return std::nullopt;
        }
        const auto& table = translations_.at(language);
        const auto it = table.find(std::string(key));
        if (it != table.end() && it->is_string()) {
            return it->get<std::string>();
        }
        return std::nullopt;
    };
    if (const auto text = lookup(language_.c_str())) {
        return *text;
    }
    if (const auto text = lookup("en_US")) {
        return *text;
    }
    if (const auto text = lookup("zh_CN")) {
        return *text;
    }
    return fallback.empty() ? std::string(key) : std::string(fallback);
}

std::wstring Translation::GetW(std::string_view key, std::wstring_view fallback) const {
    return Utf8ToWide(Get(key, WideToUtf8(fallback)));
}

AppData::AppData(std::filesystem::path root) : root_(std::move(root)) {}

std::filesystem::path DpiOverrideExecutable(const Json& data) {
    for (const char* key : {"target_program", "launch_program", "game_dir"}) {
        if (!data.contains(key) || !data[key].is_string()) continue;
        const auto value = data[key].get<std::string>();
        if (!value.empty()) return Utf8ToWide(value);
    }
    return {};
}

std::wstring UpdateDpiCompatibilityFlags(std::wstring_view current, bool enabled) {
    std::wistringstream stream{std::wstring(current)};
    std::vector<std::wstring> preserved;
    std::wstring token;
    while (stream >> token) {
        const std::wstring normalized = ToLower(token);
        if (normalized == L"highdpiaware" || normalized == L"dpiunaware" ||
            normalized == L"dpiaware" || normalized == L"gdidpiscaling" ||
            normalized == L"gdiscale" || token == L"~") {
            continue;
        }
        preserved.push_back(std::move(token));
    }

    std::wstring updated;
    if (enabled || !preserved.empty()) updated = L"~";
    for (const auto& flag : preserved) updated += L" " + flag;
    if (enabled) updated += L" DPIUNAWARE";
    return updated;
}

std::filesystem::path AppData::launch_config_dir() const {
    return root_ / L"launch_config";
}

std::filesystem::path AppData::custom_data_dir() const {
    return root_ / L"custom_data";
}

std::filesystem::path AppData::reshade_dir() const {
    return root_ / L"ReShade";
}

std::filesystem::path AppData::mod_loader_dir() const {
    return root_ / L"MOD_loader";
}

std::filesystem::path AppData::config_path(std::string_view name) const {
    return launch_config_dir() / (Utf8ToWide(name) + L".json");
}

std::filesystem::path AppData::resource_path(std::wstring_view relative) const {
    const auto direct = root_ / relative;
    if (FileExists(direct)) {
        return direct;
    }
    const auto internal = root_ / L"_internal" / relative;
    return FileExists(internal) ? internal : direct;
}

bool AppData::Load() {
    std::error_code ec;
    std::filesystem::create_directories(launch_config_dir(), ec);
    std::filesystem::create_directories(custom_data_dir(), ec);
    std::filesystem::create_directories(mod_loader_dir(), ec);

    globals_ = ReadJson(custom_data_dir() / L"global_settings.json").value_or(Json::object());
    custom_configs_ =
        ReadJson(custom_data_dir() / L"custom_configs.json").value_or(Json::object());
    if (!globals_.contains("reshade_enabled")) {
        globals_["reshade_enabled"] = true;
    }
    return true;
}

bool AppData::SaveGlobals() const {
    return WriteJsonAtomic(custom_data_dir() / L"global_settings.json", globals_);
}

bool AppData::SaveCustomConfigs() const {
    return WriteJsonAtomic(custom_data_dir() / L"custom_configs.json", custom_configs_);
}

std::string AppData::LastSelectedConfig() const {
    if (globals_.contains("last_selected_config") &&
        globals_["last_selected_config"].is_string()) {
        return globals_["last_selected_config"].get<std::string>();
    }
    return {};
}

void AppData::SetLastSelectedConfig(std::string_view name) {
    globals_["last_selected_config"] = name;
    SaveGlobals();
}

std::string AppData::BackgroundImage() const {
    if (globals_.contains("background_image") &&
        globals_["background_image"].is_string()) {
        return globals_["background_image"].get<std::string>();
    }
    return {};
}

void AppData::SetBackgroundImage(const std::filesystem::path& path) {
    globals_["background_image"] = WideToUtf8(path.wstring());
    SaveGlobals();
}

std::optional<SIZE> AppData::WindowClientSize() const {
    if (!globals_.contains("window_size") ||
        !globals_["window_size"].is_object()) {
        return std::nullopt;
    }
    const auto& size = globals_["window_size"];
    if (!size.contains("width") || !size["width"].is_number_integer() ||
        !size.contains("height") || !size["height"].is_number_integer()) {
        return std::nullopt;
    }
    const int width = size["width"].get<int>();
    const int height = size["height"].get<int>();
    if (width <= 0 || height <= 0) return std::nullopt;
    return SIZE{width, height};
}

bool AppData::SetWindowClientSize(SIZE size) {
    if (size.cx <= 0 || size.cy <= 0) return false;
    globals_["window_size"] = {
        {"width", size.cx},
        {"height", size.cy},
    };
    return SaveGlobals();
}

std::string AppData::DisplayName(std::string_view config_name) const {
    const auto it = custom_configs_.find(std::string(config_name));
    if (it != custom_configs_.end() && it->contains("display_name") &&
        (*it)["display_name"].is_string()) {
        return (*it)["display_name"].get<std::string>();
    }
    return std::string(config_name);
}

std::string AppData::CustomIcon(std::string_view config_name) const {
    const auto it = custom_configs_.find(std::string(config_name));
    if (it != custom_configs_.end() && it->contains("custom_icon_path") &&
        (*it)["custom_icon_path"].is_string()) {
        return (*it)["custom_icon_path"].get<std::string>();
    }
    return {};
}

bool AppData::SetCustomData(std::string_view config_name,
                            std::string_view display_name,
                            std::string_view custom_icon) {
    custom_configs_[std::string(config_name)] = {
        {"display_name", display_name},
        {"custom_icon_path", custom_icon.empty() ? Json(nullptr) : Json(custom_icon)},
    };
    return SaveCustomConfigs();
}

bool AppData::RemoveCustomData(std::string_view config_name) {
    custom_configs_.erase(std::string(config_name));
    return SaveCustomConfigs();
}

ConfigManager::ConfigManager(const AppData& app) : app_(app) {}

std::vector<LaunchProfile> ConfigManager::ListProfiles() const {
    std::vector<LaunchProfile> profiles;
    std::error_code ec;
    if (!DirectoryExists(app_.launch_config_dir())) {
        return profiles;
    }
    for (const auto& entry : std::filesystem::directory_iterator(app_.launch_config_dir(), ec)) {
        if (ec || !entry.is_regular_file() || entry.path().extension() != L".json") {
            continue;
        }
        auto profile = Load(WideToUtf8(entry.path().stem().wstring()));
        if (profile) {
            profiles.push_back(std::move(*profile));
        }
    }
    std::sort(profiles.begin(), profiles.end(), [](const auto& left, const auto& right) {
        return _wcsicmp(Utf8ToWide(left.display_name).c_str(),
                        Utf8ToWide(right.display_name).c_str()) < 0;
    });
    return profiles;
}

std::optional<LaunchProfile> ConfigManager::Load(std::string_view config_name) const {
    const auto data = ReadJson(app_.config_path(config_name));
    if (!data || !data->is_object()) {
        return std::nullopt;
    }
    LaunchProfile profile;
    profile.config_name = std::string(config_name);
    profile.display_name = app_.DisplayName(config_name);
    profile.custom_icon = app_.CustomIcon(config_name);
    if (data->contains("mode")) {
        if (!(*data)["mode"].is_string()) return std::nullopt;
        profile.mode = (*data)["mode"].get<std::string>();
    }
    for (const char* key : {"game_dir", "launch_program", "target_program"}) {
        if (!data->contains(key) || !(*data)[key].is_string()) continue;
        profile.game_exe =
            Utf8ToWide((*data)[key].get<std::string>());
        if (!profile.game_exe.empty()) break;
    }
    profile.data = *data;
    return profile;
}

bool ConfigManager::Save(std::string_view config_name, const Json& data) const {
    return WriteJsonAtomic(app_.config_path(config_name), data);
}

bool ConfigManager::Delete(std::string_view config_name) const {
    return DeleteFileW(app_.config_path(config_name).c_str()) != FALSE;
}

std::string ConfigManager::GameName(const std::filesystem::path& exe) const {
    return WideToUtf8(exe.stem().wstring());
}

std::vector<XXMIModuleDefinition> ConfigManager::XXMIModules() const {
    return LoadXXMIModules(app_.resource_path(L"version.json"));
}

std::vector<GamePresetDefinition> ConfigManager::GamePresets() const {
    return LoadGamePresets(app_.resource_path(L"version.json"));
}

std::string ConfigManager::BuiltinDisplayName(const std::filesystem::path& exe) const {
    return ToLower(GameName(exe)) == "azurpromilia" ? "蓝色星原" : std::string{};
}

Json ConfigManager::ReadVersionConfig() const {
    return ReadJson(app_.resource_path(L"version.json")).value_or(Json::object());
}

BuiltinModLoaderInfo ConfigManager::ResolveBuiltinModLoader(
    const std::filesystem::path& game_exe) const {
    BuiltinModLoaderInfo info;
    info.folder_name = GameName(game_exe);
    info.display_name = BuiltinDisplayName(game_exe);

    const Json version = ReadVersionConfig();
    if (!version.contains("builtin_mod_loaders") ||
        !version["builtin_mod_loaders"].is_array()) {
        return info;
    }

    const std::string executable =
        ToLower(WideToUtf8(game_exe.filename().wstring()));
    for (const auto& item : version["builtin_mod_loaders"]) {
        if (!item.is_object() || !item.contains("exe_names") ||
            !item["exe_names"].is_array()) {
            continue;
        }
        bool matches = false;
        for (const auto& name : item["exe_names"]) {
            if (name.is_string() &&
                ToLower(name.get<std::string>()) == executable) {
                matches = true;
                break;
            }
        }
        if (!matches) continue;

        info.folder_name =
            item.value("folder_name", info.folder_name);
        info.display_name =
            item.value("display_name", info.display_name);
        info.download_url =
            item.value("download_url", std::string{});
        info.download_size =
            item.value("size", std::uint64_t{0});
        info.sha256 = ToLower(item.value("sha256", std::string{}));
        return info;
    }
    return info;
}

std::string ConfigManager::DetermineXXMIModule(
    const std::filesystem::path& game_exe) const {
    if (const auto definition = FindXXMIModuleDefinition(
            XXMIModules(), game_exe.filename().wstring())) {
        return definition->module;
    }
    const auto game = ToLower(GameName(game_exe));
    const Json version = ReadVersionConfig();
    const std::string wanted_key = "xxmi_launch_args_" + game;
    for (auto it = version.begin(); it != version.end(); ++it) {
        if (ToLower(it.key()) != wanted_key || !it.value().is_array()) {
            continue;
        }
        const auto& args = it.value();
        for (size_t index = 0; index + 1 < args.size(); ++index) {
            if (args[index].is_string() &&
                args[index].get<std::string>() == "--xxmi") {
                return args[index + 1].get<std::string>();
            }
        }
    }
    if (game == "yuanshen" || game == "genshinimpact") return "GIMI";
    if (game == "bh3") return "HIMI";
    if (game == "starrail") return "SRMI";
    if (game == "zenlesszonezero" || game == "zenlesszonezerobeta") {
        return "ZZMI";
    }
    if (game == "client-win64-shipping") return "WWMI";
    if (game == "endfield") return "EFMI";
    return {};
}

std::pair<std::filesystem::path, std::filesystem::path>
ConfigManager::DeterminePrograms(const std::filesystem::path& game_exe,
                                 std::wstring_view) const {
    const auto name = ToLower(game_exe.filename().wstring());
    if (name == L"client-win64-shipping.exe") {
        auto launcher = game_exe.parent_path() / L".." / L".." / L".." / L"Wuthering Waves.exe";
        launcher = std::filesystem::weakly_canonical(launcher);
        if (!FileExists(launcher)) {
            launcher = game_exe.parent_path() / L"Wuthering Waves.exe";
        }
        return {FileExists(launcher) ? launcher : game_exe, game_exe};
    }
    if (name == L"wuthering waves.exe") {
        auto target = game_exe.parent_path() / L"Client" / L"Binaries" / L"Win64" /
                      L"Client-Win64-Shipping.exe";
        return {game_exe, FileExists(target) ? target : game_exe};
    }
    return {game_exe, game_exe};
}

std::wstring ConfigManager::DefaultLaunchArguments(
    const std::filesystem::path& game_exe) const {
    const auto name = ToLower(game_exe.filename().wstring());
    if (name == L"client-win64-shipping.exe" ||
        name == L"wuthering waves.exe") {
        return L"-dx11";
    }
    return L"-force-d3d11";
}

std::filesystem::path ConfigManager::FindXXMIDll(
    const std::filesystem::path& xxmi_exe, std::string_view module) const {
    const auto root = XXMIRootFromExe(xxmi_exe);
    const auto config_path = root / L"XXMI Launcher Config.json";
    if (const auto config = ReadJson(config_path)) {
        const auto module_name = std::string(module);
        if (config->contains("Importers") && (*config)["Importers"].contains(module_name)) {
            const auto& importer = (*config)["Importers"][module_name]["Importer"];
            const auto libraries = importer.value("extra_libraries", "");
            std::istringstream lines(libraries);
            std::string line;
            while (std::getline(lines, line)) {
                if (EndsWithInsensitive(Utf8ToWide(ToLower(Trim(line))), L"d3d11.dll")) {
                    std::filesystem::path path =
                        ExpandEnvironment(Utf8ToWide(Trim(line)));
                    if (path.is_relative()) path = root / path;
                    path = CanonicalPath(path);
                    if (FileExists(path)) {
                        return path;
                    }
                }
            }
        }
    }
    return root / Utf8ToWide(std::string(module)) / L"d3d11.dll";
}

std::string UniqueProfileName(const AppData& app, std::string base) {
    if (!FileExists(app.config_path(base))) return base;
    for (int suffix = 2;; ++suffix) {
        const std::string candidate = base + "_" + std::to_string(suffix);
        if (!FileExists(app.config_path(candidate))) return candidate;
    }
}

void ApplyProgramFields(Json* data, const GamePresetTarget* preset_target,
                        const std::filesystem::path& fallback_launch,
                        const std::filesystem::path& fallback_target,
                        std::wstring_view fallback_args) {
    const auto launch = preset_target ? preset_target->launch_program
                                      : fallback_launch;
    const auto target = preset_target ? preset_target->target_program
                                      : fallback_target;
    const std::wstring args = preset_target
                                  ? preset_target->launch_args
                                  : std::wstring(fallback_args);
    (*data)["launch_program"] = WideToUtf8(launch.wstring());
    (*data)["target_program"] = WideToUtf8(target.wstring());
    (*data)["launch_args"] = WideToUtf8(args);
    (*data)["game_dir"] = WideToUtf8(target.wstring());
    (*data)["game_exe_name"] = WideToUtf8(target.filename().wstring());
    if (preset_target) {
        (*data)["process_timeout"] = preset_target->process_timeout;
    }
}

LaunchProfile PersistCreatedProfile(const AppData& app,
                                    const ConfigManager& configs,
                                    LaunchProfile profile) {
    if (!configs.Save(profile.config_name, profile.data)) {
        profile.save_error =
            "Cannot save configuration: " +
            WideToUtf8(app.config_path(profile.config_name).wstring());
        return profile;
    }
    auto& mutable_app = const_cast<AppData&>(app);
    if (!mutable_app.SetCustomData(profile.config_name, profile.display_name,
                                   profile.custom_icon)) {
        configs.Delete(profile.config_name);
        profile.save_error =
            "Cannot save custom configuration data: " +
            WideToUtf8(
                (app.custom_data_dir() / L"custom_configs.json").wstring());
    }
    return profile;
}

LaunchProfile ConfigManager::CreateXXMI(const std::filesystem::path& game_exe,
                                        const std::filesystem::path& xxmi_exe,
                                        bool enable_reshade) const {
    const auto game_name = GameName(game_exe);
    std::string config_name = game_name + "_xxmi";
    for (int suffix = 2; FileExists(app_.config_path(config_name)); ++suffix) {
        config_name = game_name + "_xxmi_" + std::to_string(suffix);
    }
    const auto info = ResolveXXMIPrograms(XXMIModules(), game_exe, xxmi_exe);
    if (!info) {
        LaunchProfile profile{
            config_name, config_name, "", game_exe, "xxmi", Json::object(), {}};
        profile.save_error =
            "Cannot determine the XXMI module for " +
            WideToUtf8(game_exe.filename().wstring());
        return profile;
    }
    const auto module = info->module;
    const auto dll = FindXXMIDll(xxmi_exe, module);
    if (!FileExists(dll)) {
        LaunchProfile profile{
            config_name, config_name, "", game_exe, "xxmi", Json::object(), {}};
        profile.save_error =
            "Cannot find the XXMI module DLL: " + WideToUtf8(dll.wstring());
        return profile;
    }
    Json data = {
        {"launch_program", WideToUtf8(info->launch_program.wstring())},
        {"target_program", WideToUtf8(info->target_program.wstring())},
        {"launch_args", WideToUtf8(info->launch_args)},
        {"game_dir", WideToUtf8(info->target_program.wstring())},
        {"game_exe_name", WideToUtf8(info->target_program.filename().wstring())},
        {"process_timeout", info->process_timeout},
        {"dll_files", Json::array({WideToUtf8(dll.wstring())})},
        {"xxmi_launcher_path", WideToUtf8(xxmi_exe.wstring())},
        {"xxmi_exe_name", WideToUtf8(xxmi_exe.filename().wstring())},
        {"xxmi_module", module},
        {"mode", "xxmi"},
        {"injection_method", "direct"},
        {"pre_launch_command", ""},
        {"pre_launch_wait_seconds", 0},
    };
    if (enable_reshade) {
        data["reshade_dll"] = "ReShade64.dll";
    }
    return PersistCreatedProfile(
        app_, *this,
        LaunchProfile{config_name, config_name, "", game_exe, "xxmi",
                      std::move(data), {}});
}

LaunchProfile ConfigManager::CreateBuiltin(
    const std::filesystem::path& game_exe, bool enable_reshade) const {
    return CreateBuiltin(game_exe, enable_reshade, nullptr);
}

LaunchProfile ConfigManager::CreateGame(
    const std::filesystem::path& game_exe, bool enable_reshade) const {
    return CreateGame(game_exe, enable_reshade, nullptr);
}

LaunchProfile ConfigManager::CreateCustom(
    const std::filesystem::path& game_exe,
    const std::vector<std::filesystem::path>& dlls,
    bool enable_reshade) const {
    return CreateCustom(game_exe, dlls, enable_reshade, nullptr);
}
LaunchProfile ConfigManager::CreateBuiltin(
    const std::filesystem::path& game_exe, bool enable_reshade,
    const GamePresetTarget* preset_target) const {
    const auto game_name = GameName(game_exe);
    const auto config_name = UniqueProfileName(app_, game_name + "_builtin");
    const auto [fallback_launch, fallback_target] =
        DeterminePrograms(game_exe, L"builtin");
    const auto launch = preset_target ? preset_target->launch_program
                                      : fallback_launch;
    const auto target = preset_target ? preset_target->target_program
                                      : fallback_target;
    const auto loader_info = ResolveBuiltinModLoader(target);
    const auto loader =
        app_.mod_loader_dir() / Utf8ToWide(loader_info.folder_name);
    const auto d3d11 = loader / L"d3d11.dll";
    Json dll_files = Json::array();
    if (FileExists(d3d11)) {
        dll_files.push_back(WideToUtf8(d3d11.wstring()));
    }
    Json data = {
        {"mod_loader_dir", WideToUtf8(loader.wstring())},
        {"d3d11_path", WideToUtf8(d3d11.wstring())},
        {"d3d11_exists", FileExists(d3d11)},
        {"dll_files", std::move(dll_files)},
        {"dll_list_editable", true},
        {"mode", "builtin"},
        {"injection_method", "direct"},
        {"pre_launch_command", ""},
        {"pre_launch_wait_seconds", 0},
    };
    ApplyProgramFields(&data, preset_target, launch, target,
                       ToLower(game_name) == "azurpromilia"
                           ? L"-start=azurpromilia_launcher"
                           : DefaultLaunchArguments(game_exe));
    if (enable_reshade) {
        data["reshade_dll"] = "ReShade64.dll";
    }
    const auto display = loader_info.display_name;
    return PersistCreatedProfile(
        app_, *this,
        LaunchProfile{config_name,
                      display.empty() ? config_name : display, "", target,
                      "builtin", std::move(data), {}});
}

LaunchProfile ConfigManager::CreateGame(
    const std::filesystem::path& game_exe, bool enable_reshade,
    const GamePresetTarget* preset_target) const {
    const auto game_name = GameName(game_exe);
    const auto config_name = UniqueProfileName(app_, game_name + "_reshade");
    const auto [fallback_launch, fallback_target] =
        DeterminePrograms(game_exe, L"game");
    const auto target = preset_target ? preset_target->target_program
                                      : fallback_target;
    Json data = {
        {"mode", "game"},
        {"injection_method", "direct"},
        {"pre_launch_command", ""},
        {"pre_launch_wait_seconds", 0},
    };
    ApplyProgramFields(&data, preset_target, fallback_launch, target,
                       DefaultLaunchArguments(game_exe));
    if (enable_reshade) {
        data["reshade_dll"] = "ReShade64.dll";
    }
    return PersistCreatedProfile(
        app_, *this,
        LaunchProfile{config_name, config_name, "", target, "game",
                      std::move(data), {}});
}

LaunchProfile ConfigManager::CreateCustom(
    const std::filesystem::path& game_exe,
    const std::vector<std::filesystem::path>& dlls, bool enable_reshade,
    const GamePresetTarget* preset_target) const {
    const auto game_name = GameName(game_exe);
    const auto config_name = UniqueProfileName(app_, game_name + "_custom");
    const auto [fallback_launch, fallback_target] =
        DeterminePrograms(game_exe, L"custom");
    const auto target = preset_target ? preset_target->target_program
                                      : fallback_target;
    Json dll_array = Json::array();
    bool include_reshade = enable_reshade;
    std::vector<std::wstring> seen;
    for (const auto& dll : dlls) {
        if (_wcsicmp(dll.filename().c_str(), L"ReShade64.dll") == 0) {
            include_reshade = true;
            continue;
        }
        const std::wstring key = ToLower(dll.wstring());
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
            continue;
        }
        seen.push_back(key);
        dll_array.push_back(WideToUtf8(dll.wstring()));
    }
    Json data = {
        {"dll_files", std::move(dll_array)},
        {"mode", "custom"},
        {"injection_method", "direct"},
        {"pre_launch_command", ""},
        {"pre_launch_wait_seconds", 0},
    };
    ApplyProgramFields(&data, preset_target, fallback_launch, target,
                       DefaultLaunchArguments(game_exe));
    if (include_reshade) {
        data["reshade_dll"] = "ReShade64.dll";
    }
    return PersistCreatedProfile(
        app_, *this,
        LaunchProfile{config_name, config_name, "", target, "custom",
                      std::move(data), {}});
}

}  // namespace rs
