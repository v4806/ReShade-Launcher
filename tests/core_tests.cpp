#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/common.h"
#include "game/game.h"
#include "miniz.h"
#include "update/update_internal.h"

namespace {

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << '\n';
        std::exit(1);
    }
}

void WriteEmpty(const std::filesystem::path& path) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).put('\0');
}

bool WriteZip(const std::filesystem::path& path) {
    mz_zip_archive archive{};
    if (!mz_zip_writer_init_file(
            &archive, rs::WideToUtf8(path.wstring()).c_str(), 0)) {
        return false;
    }
    const char loader[] = "loader";
    const char core[] = "core";
    bool ok =
        mz_zip_writer_add_mem(&archive, "d3d11.dll", loader,
                              sizeof(loader) - 1, MZ_BEST_COMPRESSION) &&
        mz_zip_writer_add_mem(&archive, "Core/main.ini", core,
                              sizeof(core) - 1, MZ_BEST_COMPRESSION);
    ok = mz_zip_writer_finalize_archive(&archive) && ok;
    ok = mz_zip_writer_end(&archive) && ok;
    return ok;
}

using ShaderPackEntry = std::pair<std::string, std::string>;

rs::Json BuildShaderPackManifest(
    const std::filesystem::path& scratch,
    std::string_view kind,
    const std::vector<ShaderPackEntry>& entries) {
    rs::Json files = rs::Json::array();
    for (size_t index = 0; index < entries.size(); ++index) {
        const auto source =
            scratch / (std::string(kind) + "-" + std::to_string(index) + ".bin");
        rs::WriteUtf8Atomic(source, entries[index].second);
        files.push_back({
            {"path", entries[index].first},
            {"size", entries[index].second.size()},
            {"sha256", rs::Sha256File(source)},
        });
    }
    return {
        {"schema_version", 1},
        {"pack_id", std::string(kind) + "-test"},
        {"kind", std::string(kind)},
        {"files", files},
    };
}

bool WriteShaderPack(const std::filesystem::path& path,
                     const rs::Json& manifest,
                     const std::vector<ShaderPackEntry>& entries) {
    std::filesystem::create_directories(path.parent_path());
    mz_zip_archive archive{};
    if (!mz_zip_writer_init_file(
            &archive, rs::WideToUtf8(path.wstring()).c_str(), 0)) {
        return false;
    }
    const std::string manifest_text = manifest.dump(2);
    bool ok = mz_zip_writer_add_mem(
        &archive, "pack.json", manifest_text.data(), manifest_text.size(),
        MZ_BEST_COMPRESSION);
    for (const auto& [name, content] : entries) {
        if (!ok) break;
        ok = mz_zip_writer_add_mem(
            &archive, name.c_str(), content.data(), content.size(),
            MZ_BEST_COMPRESSION);
    }
    ok = mz_zip_writer_finalize_archive(&archive) && ok;
    ok = mz_zip_writer_end(&archive) && ok;
    return ok;
}

DWORD WaitForPidFile(const std::filesystem::path& path) {
    for (int attempt = 0; attempt < 50; ++attempt) {
        std::ifstream file(path);
        long long pid = 0;
        if (file >> pid && pid > 0) {
            return static_cast<DWORD>(pid);
        }
        Sleep(100);
    }
    return 0;
}

bool WaitForProcessState(DWORD pid, bool running) {
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (rs::ProcessManager::IsProcessIdPresent(pid) == running) {
            return true;
        }
        Sleep(100);
    }
    return false;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--shader-mode-switch") {
        rs::AppData installed(argv[2]);
        installed.Load();
        rs::ShaderPackManager shader_packs(installed);
        std::string error;
        if (!shader_packs.Recover()) {
            std::cerr << "FAILED: installed shader recovery: "
                      << shader_packs.StateError() << '\n';
            return 1;
        }
        if (!shader_packs.SetMode(rs::ShaderPackManager::Mode::Full, true,
                                  &error)) {
            std::cerr << "FAILED: switch to full: " << error << '\n';
            return 1;
        }
        if (shader_packs.CurrentMode() != rs::ShaderPackManager::Mode::Full) {
            std::cerr << "FAILED: full mode was not activated\n";
            return 1;
        }
        if (!shader_packs.SetMode(rs::ShaderPackManager::Mode::Lite, true,
                                  &error)) {
            std::cerr << "FAILED: switch back to lite: " << error << '\n';
            return 1;
        }
        if (shader_packs.CurrentMode() != rs::ShaderPackManager::Mode::Lite) {
            std::cerr << "FAILED: lite mode was not restored\n";
            return 1;
        }
        std::cout << "installed shader mode switch passed\n";
        return 0;
    }

    const auto temp = std::filesystem::temp_directory_path() /
                      (L"ReShadeLauncherCxxTests-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp, ec);
    std::filesystem::create_directories(temp);

    rs::AppData app(temp);
    app.Load();
    Check(!app.WindowClientSize(), "window size starts unset");
    Check(app.SetWindowClientSize(SIZE{812, 644}),
          "window size persisted");
    rs::AppData reloaded_app(temp);
    reloaded_app.Load();
    const auto saved_window_size = reloaded_app.WindowClientSize();
    Check(saved_window_size && saved_window_size->cx == 812 &&
              saved_window_size->cy == 644,
          "window size restored");
    rs::WriteUtf8Atomic(
        temp / L"version.json",
        R"({
  "builtin_mod_loaders": [
    {
      "folder_name": "APMI",
      "display_name": "蓝色星原",
      "exe_names": ["AzurPromilia.exe"],
      "download_url": "https://example.invalid/APMI.zip",
      "size": 6,
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
    },
    {
      "folder_name": "ZZMI",
      "display_name": "绝区零",
      "exe_names": ["ZenlessZoneZero.exe", "ZenlessZoneZeroBeta.exe"],
      "download_url": "https://example.invalid/ZZMI.zip",
      "size": 6,
      "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
    }
  ]
})");
    const rs::Json dpi_config = {
        {"launch_program", "D:/game/Launcher/Launcher.exe"},
        {"target_program", "D:/game/Endfield/Endfield.exe"},
        {"game_dir", "D:/game/Endfield/Endfield.exe"},
    };
    Check(rs::DpiOverrideExecutable(dpi_config).filename() == L"Endfield.exe",
          "DPI override targets the injected process");
    Check(rs::UpdateDpiCompatibilityFlags(
              L"~ RUNASADMIN", true) ==
              L"~ RUNASADMIN DPIUNAWARE",
          "DPI override emits Windows system-scaling flags");
    Check(rs::UpdateDpiCompatibilityFlags(
              L"~ GDIDPISCALING DPIUNAWARE", false).empty(),
          "DPI override removal clears system-scaling flags");

    rs::ConfigManager configs(app);
    const auto presets = rs::LoadGamePresets(temp / L"version.json");
    Check(presets.size() == 8, "all game presets are available");
    auto find_preset = [&](std::string_view id) {
        const auto it = std::find_if(
            presets.begin(), presets.end(),
            [&](const auto& value) { return value.id == id; });
        Check(it != presets.end(), "requested game preset exists");
        return *it;
    };
    const auto modules = configs.XXMIModules();

    const auto gimi_root = temp / L"preset-gimi";
    WriteEmpty(gimi_root / L"YuanShen.exe");
    WriteEmpty(gimi_root / L"GenshinImpact.exe");
    std::filesystem::create_directories(gimi_root / L"GenshinImpact_Data");
    const auto cn_target = rs::ResolveGamePresetTarget(
        find_preset("yuanshen_cn"), modules, gimi_root / L"YuanShen.exe");
    Check(cn_target && cn_target->target_program.filename() == L"YuanShen.exe",
          "Genshin CN preset resolves YuanShen.exe");
    const auto global_target = rs::ResolveGamePresetTarget(
        find_preset("genshin_global"), modules,
        gimi_root / L"GenshinImpact.exe");
    Check(global_target &&
              global_target->target_program.filename() == L"GenshinImpact.exe",
          "Genshin global preset resolves GenshinImpact.exe");

    const auto himi_root = temp / L"preset-himi";
    WriteEmpty(himi_root / L"BH3.exe");
    std::filesystem::create_directories(himi_root / L"BH3_Data");
    Check(rs::ResolveGamePresetTarget(find_preset("bh3"), modules,
                                     himi_root / L"BH3.exe")
              .has_value(),
          "HIMI preset resolves");

    const auto srmi_root = temp / L"preset-srmi";
    WriteEmpty(srmi_root / L"StarRail.exe");
    std::filesystem::create_directories(srmi_root / L"StarRail_Data");
    Check(rs::ResolveGamePresetTarget(find_preset("starrail"), modules,
                                     srmi_root / L"StarRail.exe")
              .has_value(),
          "SRMI preset resolves");

    const auto zzmi_root = temp / L"preset-zzmi";
    WriteEmpty(zzmi_root / L"ZenlessZoneZeroBeta.exe");
    std::filesystem::create_directories(zzmi_root / L"ZenlessZoneZero_Data");
    Check(rs::ResolveGamePresetTarget(find_preset("zenless"), modules,
                                     zzmi_root / L"ZenlessZoneZeroBeta.exe")
              .has_value(),
          "ZZMI beta preset resolves");

    const auto preset_wuwa_root = temp / L"preset-wuwa";
    const auto preset_wuwa_wrapper =
        preset_wuwa_root / L"Wuthering Waves.exe";
    const auto preset_wuwa_client =
        preset_wuwa_root / L"Client" / L"Binaries" / L"Win64" /
        L"Client-Win64-Shipping.exe";
    WriteEmpty(preset_wuwa_wrapper);
    WriteEmpty(preset_wuwa_client);
    std::filesystem::create_directories(preset_wuwa_root / L"Engine");
    const auto preset_wuwa_target = rs::ResolveGamePresetTarget(
        find_preset("wuthering"), modules, preset_wuwa_wrapper);
    std::error_code wuwa_path_error;
    const bool preset_wuwa_paths_match =
        preset_wuwa_target &&
        std::filesystem::equivalent(preset_wuwa_target->launch_program,
                                    preset_wuwa_wrapper, wuwa_path_error) &&
        std::filesystem::equivalent(preset_wuwa_target->target_program,
                                    preset_wuwa_client, wuwa_path_error);
    Check(preset_wuwa_paths_match,
          "WWMI preset separates wrapper and injection target");

    const auto preset_efmi_root = temp / L"preset-efmi";
    const auto preset_efmi_exe = preset_efmi_root / L"Endfield.exe";
    WriteEmpty(preset_efmi_exe);
    std::filesystem::create_directories(preset_efmi_root / L"Endfield_Data");
    const auto preset_efmi_target = rs::ResolveGamePresetTarget(
        find_preset("endfield"), modules, preset_efmi_exe);
    std::error_code efmi_path_error;
    const bool preset_efmi_paths_match =
        preset_efmi_target &&
        std::filesystem::equivalent(preset_efmi_target->target_program,
                                    preset_efmi_exe, efmi_path_error);
    Check(preset_efmi_paths_match &&
              preset_efmi_target->launch_args == L"-force-d3d11",
          "EFMI preset falls back to direct Endfield launch");

    const auto azure_root = temp / L"preset-azure" / L"AzurPromilia_Game";
    const auto azure_exe = azure_root / L"AzurPromilia.exe";
    WriteEmpty(azure_exe);
    std::filesystem::create_directories(azure_root / L"AzurPromilia_Data");
    const auto azure_target = rs::ResolveGamePresetTarget(
        find_preset("azurpromilia"), modules, azure_exe);
    std::error_code azure_path_error;
    const bool azure_paths_match =
        azure_target &&
        std::filesystem::equivalent(azure_target->launch_program, azure_exe,
                                    azure_path_error) &&
        std::filesystem::equivalent(azure_target->target_program, azure_exe,
                                    azure_path_error);
    Check(azure_paths_match &&
              azure_target->launch_args == L"-start=azurpromilia_launcher",
          "Azur Promilia preset uses the launch template");

    const auto game = temp / L"game" / L"AzurPromilia.exe";
    WriteEmpty(game);
    WriteEmpty(temp / L"MOD_loader" / L"APMI" / L"d3d11.dll");

    const auto builtin = configs.CreateBuiltin(game, true);
    Check(builtin.save_error.empty(), "builtin configuration persisted");
    Check(builtin.data["launch_args"] == "-start=azurpromilia_launcher",
          "Azur Promilia launch arguments");
    Check(builtin.display_name == "蓝色星原", "Azur Promilia display name");
    Check(builtin.data.contains("d3d11_path"), "builtin d3d11 discovery");
    Check(builtin.data["dll_files"].size() == 1 &&
              builtin.data["dll_files"][0].is_string() &&
              std::filesystem::path(rs::Utf8ToWide(
                  builtin.data["dll_files"][0].get<std::string>()))
                      .filename() == L"d3d11.dll",
          "builtin loader is present in the editable DLL list");
    const auto missing_loader_game = temp / L"game" / L"UnknownGame.exe";
    WriteEmpty(missing_loader_game);
    const auto missing_loader_config =
        configs.CreateBuiltin(missing_loader_game, true);
    Check(missing_loader_config.save_error.empty(),
          "builtin configuration without loader persisted");
    Check(missing_loader_config.data.contains("d3d11_path") &&
              missing_loader_config.data["d3d11_exists"] == false,
          "builtin loader path is retained for later manual installation");
    Check(builtin.data.contains("reshade_dll"), "ReShade option persisted");
    const auto azur_loader = configs.ResolveBuiltinModLoader(game);
    Check(azur_loader.folder_name == "APMI" &&
              azur_loader.display_name == "蓝色星原" &&
              azur_loader.downloadable(),
          "built-in loader metadata resolves");

    const auto preset_builtin = configs.CreateBuiltin(
        game, false, &*azure_target);
    Check(preset_builtin.save_error.empty() &&
              preset_builtin.config_name == "AzurPromilia_builtin_2" &&
              preset_builtin.data["launch_args"] ==
                  "-start=azurpromilia_launcher",
          "preset built-in creation uses resolved launch fields and suffix");
    const auto preset_game = configs.CreateGame(
        preset_wuwa_target->target_program, false, &*preset_wuwa_target);
    Check(preset_game.save_error.empty() &&
              preset_game.data["launch_program"].get<std::string>().ends_with(
                  "Wuthering Waves.exe") &&
              preset_game.data["target_program"].get<std::string>().ends_with(
                  "Client-Win64-Shipping.exe"),
          "preset game creation preserves launch and injection targets");
    const auto preset_custom = configs.CreateCustom(
        azure_target->target_program, {azure_exe}, false, &*azure_target);
    Check(preset_custom.save_error.empty() &&
              preset_custom.data["launch_args"] ==
                  "-start=azurpromilia_launcher" &&
              preset_custom.data["dll_files"].size() == 1,
          "preset custom creation keeps user DLLs and launch fields");

    const auto loaded = configs.Load(builtin.config_name);
    Check(loaded.has_value(), "configuration reload");
    Check(loaded->data["mode"] == "builtin", "configuration mode reload");

    rs::WriteUtf8Atomic(
        app.config_path("invalid_mode"),
        "{\"mode\":null,\"game_dir\":\"invalid.exe\"}");
    const auto profiles = configs.ListProfiles();
    Check(std::none_of(profiles.begin(), profiles.end(),
                       [](const auto& profile) {
                           return profile.config_name == "invalid_mode";
                       }),
          "invalid configuration mode skipped");

    const auto beta_game =
        temp / L"game" / L"ZenlessZoneZeroBeta.exe";
    WriteEmpty(beta_game);
    const auto beta_xxmi_exe =
        temp / L"XXMI" / L"Resources" / L"Bin" / L"XXMI Launcher.exe";
    WriteEmpty(temp / L"XXMI" / L"ZZMI" / L"d3d11.dll");
    WriteEmpty(beta_xxmi_exe);
    const auto launcher_candidates = rs::XXMIScanner::FindLaunchersDeep(
        {beta_xxmi_exe}, nullptr);
    std::error_code launcher_path_error;
    const bool found_saved_launcher = std::any_of(
        launcher_candidates.begin(), launcher_candidates.end(),
        [&](const auto& candidate) {
            return std::filesystem::equivalent(candidate.program, beta_xxmi_exe,
                                               launcher_path_error);
        });
    Check(found_saved_launcher,
          "XXMI launcher candidate is found from a saved path");
    Check(rs::XXMIScanner::ValidateLauncher(beta_xxmi_exe),
          "valid XXMI launcher root is accepted");
    const auto invalid_launcher =
        temp / L"Invalid XXMI" / L"XXMI Launcher.exe";
    WriteEmpty(invalid_launcher);
    Check(!rs::XXMIScanner::ValidateLauncher(invalid_launcher),
          "XXMI launcher outside a valid root is rejected");
    const auto beta_xxmi = configs.CreateXXMI(
        beta_game, beta_xxmi_exe, false);
    Check(beta_xxmi.save_error.empty(),
          "Zenless Zone Zero Beta XXMI configuration persisted");
    Check(beta_xxmi.data["xxmi_module"] == "ZZMI",
          "Zenless Zone Zero Beta maps to ZZMI");
    Check(beta_xxmi.data["dll_files"].size() == 1,
          "XXMI module DLL is recorded");
    const auto beta_loader = configs.ResolveBuiltinModLoader(beta_game);
    Check(beta_loader.folder_name == "ZZMI",
          "Zenless Zone Zero Beta maps to the production loader");
    Check(beta_xxmi.data["launch_args"] == "",
          "Zenless Zone Zero Beta uses empty XXMI launch arguments");
    Check(beta_xxmi.data["process_timeout"] == 30,
          "Zenless Zone Zero Beta uses the default XXMI timeout");

    const auto gimi_game = temp / L"game" / L"YuanShen.exe";
    WriteEmpty(gimi_game);
    WriteEmpty(temp / L"XXMI" / L"GIMI" / L"d3d11.dll");
    const auto gimi = configs.CreateXXMI(gimi_game, beta_xxmi_exe, false);
    Check(gimi.save_error.empty(), "GIMI YuanShen configuration persisted");
    Check(gimi.data["launch_program"] == gimi.data["target_program"],
          "GIMI keeps launch and target together");
    Check(gimi.data["launch_args"] == "",
          "GIMI does not force the old D3D11 argument");
    const auto gimi_second = configs.CreateXXMI(gimi_game, beta_xxmi_exe, false);
    Check(gimi_second.config_name == "YuanShen_xxmi_2",
          "new XXMI profile name does not overwrite an existing profile");

    const auto wuwa_root = temp / L"wuwa";
    const auto wuwa_client = wuwa_root / L"Client" / L"Binaries" / L"Win64" /
                             L"Client-Win64-Shipping.exe";
    const auto wuwa_wrapper = wuwa_root / L"Wuthering Waves.exe";
    WriteEmpty(wuwa_client);
    WriteEmpty(wuwa_wrapper);
    std::filesystem::create_directories(wuwa_root / L"Client" / L"Content" / L"HD");
    std::filesystem::create_directories(wuwa_root / L"Engine");
    WriteEmpty(temp / L"XXMI" / L"WWMI" / L"d3d11.dll");
    const auto wuwa = configs.CreateXXMI(wuwa_client, beta_xxmi_exe, false);
    Check(wuwa.save_error.empty(), "WWMI configuration persisted");
    Check(wuwa.data["target_program"].get<std::string>().ends_with(
              "Client-Win64-Shipping.exe"),
          "WWMI keeps the client as the injection target");
    Check(wuwa.data["launch_program"].get<std::string>().ends_with(
              "Wuthering Waves.exe"),
          "WWMI uses the wrapper as the launch program");
    Check(wuwa.data["launch_args"] == "-dx11 -krqlv=hd",
          "WWMI appends the detected resource tier");

    const auto efmi_root = temp / L"efmi";
    const auto efmi_game_root = efmi_root / L"games" / L"EndField Game";
    const auto efmi_target = efmi_game_root / L"Endfield.exe";
    const auto efmi_launcher = efmi_root / L"Launcher.exe";
    WriteEmpty(efmi_target);
    WriteEmpty(efmi_launcher);
    std::filesystem::create_directories(efmi_game_root / L"Endfield_Data");
    WriteEmpty(temp / L"XXMI" / L"EFMI" / L"d3d11.dll");
    const auto efmi_xxmi_config = temp / L"XXMI" / L"XXMI Launcher Config.json";
    Check(rs::WriteJsonAtomic(
              efmi_xxmi_config,
              rs::Json{{"Importers",
                         {{"EFMI",
                           {{"Importer",
                             {{"game_folder", rs::WideToUtf8(efmi_game_root.wstring())},
                              {"launcher_folder", rs::WideToUtf8(efmi_root.wstring())}}}}}}}}),
          "EFMI XXMI config fixture written");
    auto combined_xxmi_config = rs::ReadJson(efmi_xxmi_config);
    Check(combined_xxmi_config.has_value(), "XXMI config readable");
    (*combined_xxmi_config)["Importers"]["WWMI"] = {
        {"Importer", {{"game_folder", rs::WideToUtf8(wuwa_root.wstring())}}}};
    Check(rs::WriteJsonAtomic(efmi_xxmi_config, *combined_xxmi_config),
          "WWMI XXMI config fixture written");
    const auto efmi = configs.CreateXXMI(efmi_target, beta_xxmi_exe, false);
    Check(efmi.save_error.empty(), "EFMI configuration persisted");
    Check(efmi.data["target_program"].get<std::string>().ends_with("Endfield.exe"),
          "EFMI keeps Endfield as the injection target");
    Check(efmi.data["launch_program"].get<std::string>().ends_with("Launcher.exe"),
          "EFMI prefers the official Launcher.exe");
    Check(efmi.data["launch_args"] == "",
          "EFMI launcher does not receive direct-start arguments");
    Check(efmi.data["process_timeout"] == 60,
          "EFMI uses the extended launcher timeout");

    const auto efmi_candidates = rs::XXMIScanner::FindGames(
        L"EFMI", configs.XXMIModules(), beta_xxmi_exe.wstring(), nullptr);
    const bool found_efmi_candidate = std::any_of(
        efmi_candidates.begin(), efmi_candidates.end(), [&](const auto& candidate) {
            return candidate.target_program.filename() == L"Endfield.exe";
        });
    Check(found_efmi_candidate, "XXMI scanner finds EFMI from its config");
    const auto wuwa_candidates = rs::XXMIScanner::FindGames(
        L"WWMI", configs.XXMIModules(), beta_xxmi_exe.wstring(), nullptr);
    const bool found_wuwa_candidate = std::any_of(
        wuwa_candidates.begin(), wuwa_candidates.end(), [&](const auto& candidate) {
            return candidate.target_program.filename() == L"Client-Win64-Shipping.exe";
        });
    Check(found_wuwa_candidate, "XXMI scanner finds WWMI from its config");

    const auto loader_archive = temp / L"loader-test.zip";
    Check(WriteZip(loader_archive), "test Mod loader archive created");
    const auto existing_mod =
        temp / L"MOD_loader" / L"TestLoader" / L"Mods" / L"keep.ini";
    WriteEmpty(existing_mod);
    rs::ModLoaderManager mod_loaders(app);
    std::string loader_error;
    Check(mod_loaders.InstallArchive(loader_archive, "TestLoader",
                                     &loader_error),
          "Mod loader archive installs");
    Check(rs::FileExists(temp / L"MOD_loader" / L"TestLoader" /
                         L"d3d11.dll"),
          "Mod loader archive places d3d11.dll");
    Check(rs::FileExists(existing_mod),
          "Mod loader archive preserves user Mods");

    const auto missing_xxmi_game =
        temp / L"game" / L"StarRail.exe";
    WriteEmpty(missing_xxmi_game);
    const auto missing_xxmi = configs.CreateXXMI(
        missing_xxmi_game,
        temp / L"MissingXXMI" / L"Resources" / L"Bin" /
            L"XXMI Launcher.exe",
        false);
    Check(!missing_xxmi.save_error.empty(),
          "missing XXMI module DLL is rejected");

    const auto preset_ini = temp / L"preset" / L"d3dx_user.ini";
    const auto preset_mod = temp / L"preset" / L"Mods" / L"sample" / L"sample.ini";
    rs::WriteUtf8Atomic(
        preset_ini,
        "[Constants]\n\\ShaderFixes\\sample.ini\\$enabled = 1\n");
    rs::WriteUtf8Atomic(
        preset_mod,
        "namespace = sample\\sample.ini\n[Constants]\n$enabled = 0\n");
    std::vector<std::string> preset_log;
    const auto preset_result =
        rs::ModPresetService::Apply(preset_ini, preset_ini.parent_path() / L"Mods",
                                    [&](const std::string& line) {
                                        preset_log.push_back(line);
                                    });
    Check(preset_result.updated_files == 1, "Mod preset file updated");
    Check(!preset_log.empty(), "Mod preset progress callback");
    Check(rs::ReadUtf8(preset_mod).value_or("").find("$enabled = 1") !=
              std::string::npos,
          "Mod preset value synchronized");

    const auto preset_root = app.reshade_dir() / L"Presets";
    rs::WriteUtf8Atomic(preset_root / L"focus2.ini", "focus2-root");
    rs::WriteUtf8Atomic(preset_root / L"custom.ini", "custom-root");
    rs::WriteUtf8Atomic(preset_root / L"ignored.txt", "ignored");
    rs::WriteUtf8Atomic(preset_root / L"nested" / L"nested.ini", "nested");
    const auto beta_reshade_config =
        app.reshade_dir() / L"reshade_config" / L"ZenlessZoneZeroBeta.ini";
    rs::WriteUtf8Atomic(
        beta_reshade_config,
        "[GENERAL]\nPresetPath=.\\Presets\\focus2.ini\nNoDebugInfo=1\n");
    std::string preset_error;
    Check(rs::ReShadePresetService::PrepareFirstLaunch(
              app, beta_game, &preset_error),
          "first ReShade launch prepares game presets");
    const auto beta_presets = preset_root / L"ZenlessZoneZeroBeta";
    Check(rs::FileExists(beta_presets / L"focus2.ini") &&
              rs::FileExists(beta_presets / L"custom.ini"),
          "root ReShade INI presets copied");
    Check(!rs::FileExists(beta_presets / L"ignored.txt") &&
              !rs::FileExists(beta_presets / L"nested" / L"nested.ini"),
          "only root ReShade INI presets copied");
    Check(rs::ReadUtf8(beta_reshade_config)
                  .value_or("")
                  .find("PresetPath=.\\Presets\\ZenlessZoneZeroBeta\\focus2.ini") !=
              std::string::npos,
          "game ReShade preset path updated");

    rs::WriteUtf8Atomic(beta_presets / L"custom.ini", "user-change");
    rs::WriteUtf8Atomic(preset_root / L"late.ini", "late-root");
    rs::WriteUtf8Atomic(
        beta_reshade_config,
        "[GENERAL]\nPresetPath=.\\Presets\\manual.ini\n");
    Check(rs::ReShadePresetService::PrepareFirstLaunch(
              app, beta_game, &preset_error),
          "existing game preset directory is skipped");
    Check(rs::ReadUtf8(beta_presets / L"custom.ini").value_or("") ==
                  "user-change" &&
              !rs::FileExists(beta_presets / L"late.ini"),
          "existing game preset directory is not modified");
    Check(rs::ReadUtf8(beta_reshade_config)
                  .value_or("")
                  .find("PresetPath=.\\Presets\\manual.ini") !=
              std::string::npos,
          "existing preset path is preserved");

    const auto empty_presets = preset_root / L"ExistingGame";
    std::filesystem::create_directories(empty_presets);
    const auto existing_game = temp / L"game" / L"ExistingGame.exe";
    WriteEmpty(existing_game);
    Check(rs::ReShadePresetService::PrepareFirstLaunch(
              app, existing_game, &preset_error),
          "empty existing game preset directory is accepted");
    Check(!rs::FileExists(empty_presets / L"focus2.ini") &&
              !rs::FileExists(app.reshade_dir() / L"reshade_config" /
                              L"ExistingGame.ini"),
          "empty existing game preset directory remains untouched");

    rs::Json custom = {
        {"launch_program", rs::WideToUtf8(game.wstring())},
        {"target_program", rs::WideToUtf8(game.wstring())},
        {"injection_method", "direct"},
        {"dll_files", rs::Json::array()},
    };
    const auto reshade = temp / L"ReShade" / L"ReShade64.dll";
    const auto first = temp / L"first.dll";
    const auto second = temp / L"second.dll";
    WriteEmpty(reshade);
    WriteEmpty(first);
    WriteEmpty(second);
    custom["reshade_dll"] = "ReShade64.dll";

    rs::Json builtin_launch = {
        {"mode", "builtin"},
        {"mod_loader_dir",
         rs::WideToUtf8(
             (temp / L"MOD_loader" / L"APMI").wstring())},
        {"injection_method", "direct"},
        {"launch_program", rs::WideToUtf8(game.wstring())},
        {"target_program", rs::WideToUtf8(game.wstring())},
    };
    rs::ProcessManager builtin_processes(app);
    std::string builtin_error;
    const auto builtin_plan =
        builtin_processes.BuildInjectionPlan(builtin_launch, &builtin_error);
    Check(builtin_error.empty() && builtin_plan.direct_dlls.size() == 1 &&
              builtin_plan.direct_dlls.front().filename() == L"d3d11.dll",
          "builtin loader is resolved at launch time");
    Check(!builtin_plan.uses_reshade,
          "builtin-only plan does not prepare ReShade presets");

    rs::Json editable_builtin = builtin_launch;
    editable_builtin["dll_files"] = rs::Json::array();
    editable_builtin["dll_list_editable"] = true;
    builtin_error.clear();
    const auto empty_builtin_plan =
        builtin_processes.BuildInjectionPlan(editable_builtin, &builtin_error);
    Check(builtin_error.empty() && empty_builtin_plan.direct_dlls.empty(),
          "builtin DLL list can remove the loader without implicit fallback");

    editable_builtin["dll_files"].push_back(
        rs::WideToUtf8(first.wstring()));
    builtin_error.clear();
    const auto edited_builtin_plan =
        builtin_processes.BuildInjectionPlan(editable_builtin, &builtin_error);
    Check(builtin_error.empty() && edited_builtin_plan.direct_dlls.size() == 1 &&
              edited_builtin_plan.direct_dlls.front() == first,
          "builtin DLL list controls the injected DLLs");

    rs::Json legacy_builtin = builtin_launch;
    legacy_builtin["dll_files"] = rs::Json::array();
    legacy_builtin["dll_files"].push_back(rs::WideToUtf8(first.wstring()));
    builtin_error.clear();
    const auto legacy_builtin_plan =
        builtin_processes.BuildInjectionPlan(legacy_builtin, &builtin_error);
    Check(builtin_error.empty() && legacy_builtin_plan.direct_dlls.size() == 2 &&
              legacy_builtin_plan.direct_dlls.front().filename() ==
                  L"d3d11.dll",
          "legacy builtin configs retain implicit loader compatibility");

    const auto custom_config = configs.CreateCustom(
        game,
        {rs::Utf8ToWide("ReShade64.dll"), first, first},
        false);
    Check(custom_config.save_error.empty(),
          "custom configuration with ReShade persisted");
    Check(custom_config.data["reshade_dll"] == "ReShade64.dll",
          "custom ReShade selection enables managed ReShade");
    Check(custom_config.data["dll_files"].size() == 1,
          "custom DLLs are de-duplicated without managed ReShade");

    custom["dll_files"].push_back(rs::WideToUtf8(first.wstring()));
    custom["dll_files"].push_back(rs::WideToUtf8(second.wstring()));
    custom["dll_files"].push_back(rs::WideToUtf8(first.wstring()));
    rs::ProcessManager processes(app);
    std::string error;
    const auto plan = processes.BuildInjectionPlan(custom, &error);
    Check(error.empty(), "injection plan error");
    Check(plan.direct_dlls.size() == 3, "injection order count");
    Check(plan.direct_dlls[0].filename() == L"ReShade64.dll", "ReShade injected first");
    Check(plan.direct_dlls[1] == first, "first custom DLL injected");
    Check(plan.direct_dlls[2] == second, "second custom DLL injected");
    Check(plan.uses_reshade, "ReShade preset preparation is enabled");

    custom["reshade_dll"] = nullptr;
    error.clear();
    const auto no_reshade = processes.BuildInjectionPlan(custom, &error);
    Check(error.empty(), "null ReShade value ignored");
    Check(no_reshade.direct_dlls.size() == 2,
          "null ReShade value does not inject");
    Check(!no_reshade.uses_reshade,
          "plan without ReShade does not prepare presets");
    custom["reshade_dll"] = "ReShade64.dll";

    const auto wuthering_client =
        temp / L"game" / L"Client" / L"Binaries" / L"Win64" /
        L"Client-Win64-Shipping.exe";
    const auto wuthering_launcher = temp / L"game" / L"Wuthering Waves.exe";
    WriteEmpty(wuthering_client);
    WriteEmpty(wuthering_launcher);
    const auto wuthering = configs.CreateBuiltin(wuthering_client, false);
    std::error_code equivalent_error;
    const bool launcher_matches = std::filesystem::equivalent(
        rs::Utf8ToWide(wuthering.data["launch_program"].get<std::string>()),
        wuthering_launcher, equivalent_error);
    Check(!equivalent_error && launcher_matches,
          "Wuthering Waves launcher discovery");
    Check(wuthering.data["launch_args"] == "-dx11",
          "Wuthering Waves launch arguments");

    const auto hook_dll = temp / L"hook" / L"d3d11.dll";
    WriteEmpty(hook_dll);
    custom.erase("reshade_dll");
    custom["injection_method"] = "hook";
    custom["launch_program"] = rs::WideToUtf8(game.wstring());
    custom["target_program"] = rs::WideToUtf8(game.wstring());
    custom["dll_files"] = rs::Json::array();
    custom["dll_files"].push_back(rs::WideToUtf8(hook_dll.wstring()));
    error.clear();
    const auto hook_plan = processes.BuildInjectionPlan(custom, &error);
    Check(error.empty() && hook_plan.hook_dll == hook_dll,
          "HOOK finds d3d11.dll in dll_files");

    custom.erase("reshade_dll");
    custom["dll_files"] = rs::Json::array();
    custom["dll_files"].push_back(rs::WideToUtf8((temp / L"Missing.dll").wstring()));
    error.clear();
    const auto invalid = processes.BuildInjectionPlan(custom, &error);
    Check(!error.empty() && invalid.direct_dlls.empty(), "missing DLL rejected");

    const auto hash_file = temp / L"hash.txt";
    rs::WriteUtf8Atomic(hash_file, "abc");
    Check(rs::Sha256File(hash_file) ==
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256");

    const auto shader_pack_dir = temp / L"shader-packs";
    const std::vector<ShaderPackEntry> lite_entries = {
        {"Shaders/Shared.fx", "lite-shared"},
        {"Textures/Unicode - 副本.png", "unicode-texture"},
    };
    const std::vector<ShaderPackEntry> full_entries = {
        {"Shaders/Shared.fx", "full-shared"},
        {"Shaders/FullOnly.fx", "full-only-shader"},
        {"Textures/FullOnly.png", "full-only-texture"},
    };
    const auto lite_manifest =
        BuildShaderPackManifest(temp, "lite", lite_entries);
    const auto full_manifest =
        BuildShaderPackManifest(temp, "full", full_entries);
    Check(
        WriteShaderPack(shader_pack_dir / L"lite.zip", lite_manifest,
                        lite_entries),
        "lite shader pack fixture created");
    Check(rs::WriteUtf8Atomic(shader_pack_dir / L"full-manifest.json",
                              full_manifest.dump(2)),
          "full shader manifest fixture created");

    const auto shader_root = temp / L"ReShade" / L"reshade_shaders";
    const auto shared_shader = shader_root / L"Shaders" / L"Shared.fx";
    const auto extra_shader = shader_root / L"Shaders" / L"Extra.fx";
    const auto extra_header = shader_root / L"Shaders" / L"Shared.fxh";
    const auto extra_texture = shader_root / L"Textures" / L"Extra.png";
    const auto full_only_shader =
        shader_root / L"Shaders" / L"FullOnly.fx";
    const auto full_only_texture =
        shader_root / L"Textures" / L"FullOnly.png";
    const auto custom_shader =
        shader_root / L"Shaders" / L"Custom.fx";
    rs::WriteUtf8Atomic(shared_shader, "lite-shared");
    rs::WriteUtf8Atomic(extra_header, "// shared include");
    rs::WriteUtf8Atomic(extra_shader,
                        "#include \"Shared.fxh\"\r\n"
                        "texture ExtraTex < source = \"Extra.png\"; >");
    rs::WriteUtf8Atomic(extra_texture, "extra-texture");
    rs::WriteUtf8Atomic(full_only_shader, "full-only-shader");
    rs::WriteUtf8Atomic(full_only_texture, "full-only-texture");
    rs::WriteUtf8Atomic(custom_shader, "custom-shader");
    const auto presets_root = temp / L"ReShade" / L"Presets";
    rs::WriteUtf8Atomic(
        presets_root / L"dynamic.ini",
        "Techniques=Shared@Shared.fx,Extra@Extra.fx\r\n"
        "TechniqueSorting=FullOnly@FullOnly.fx\r\n"
        "[FullOnly.fx]\r\n");
    Check(rs::WriteUtf8Atomic(
              temp / L"custom_data" / L"shader_pack_manifest.json",
              lite_manifest.dump(2)),
          "active shader manifest fixture written");
    Check(rs::WriteUtf8Atomic(
              temp / L"custom_data" / L"shader_pack_state.json",
              rs::Json{{"mode", "lite"},
                       {"pack_id", "lite-test"},
                       {"transaction", false}}
                  .dump(2)),
          "active shader state fixture written");

    rs::ShaderPackManager shader_packs(app);
    Check(shader_packs.Recover(), "shader recovery succeeds");
    Check(!rs::FileExists(full_only_shader) &&
              !rs::FileExists(full_only_texture),
          "recovery removes known stale full-pack files");
    Check(rs::FileExists(shared_shader) && rs::FileExists(custom_shader),
          "recovery preserves lite and custom shader files");

    rs::WriteUtf8Atomic(full_only_shader, "full-only-shader");
    rs::WriteUtf8Atomic(full_only_texture, "full-only-texture");
    rs::WriteUtf8Atomic(shared_shader, "custom-shared");
    HANDLE shader_directory_lock = CreateFileW(
        shader_root.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    Check(shader_directory_lock != INVALID_HANDLE_VALUE,
          "shader directory lock opened");
    Check(shader_packs.SetMode(rs::ShaderPackManager::Mode::Lite, true,
                               &error),
          "lite switch keeps custom shader files");
    CloseHandle(shader_directory_lock);
    Check(!rs::FileExists(full_only_shader) &&
              !rs::FileExists(full_only_texture),
          "lite switch removes known stale full-pack files");
    Check(rs::FileExists(custom_shader),
          "lite switch preserves unknown custom shader files");
    Check(rs::ReadUtf8(shared_shader).value_or("") == "custom-shared",
          "lite switch preserves modified managed shader files");
    Check(rs::FileExists(extra_shader) && rs::FileExists(extra_header) &&
              rs::FileExists(extra_texture),
          "lite switch keeps dependencies used by all presets");

    rs::WriteUtf8Atomic(custom_shader, "custom-shader");
    Check(shader_packs.SetMode(rs::ShaderPackManager::Mode::Lite, false,
                               &error),
          "built-in-only lite switch succeeds");
    Check(!rs::FileExists(custom_shader),
          "built-in-only lite switch removes custom shader files");
    Check(rs::FileExists(extra_shader) && rs::FileExists(extra_texture),
          "built-in-only lite switch still keeps all preset dependencies");

    const auto empty_runtime_root = temp / L"empty-runtime";
    rs::AppData empty_runtime_app(empty_runtime_root);
    empty_runtime_app.Load();
    rs::ShaderPackManager empty_shader_packs(empty_runtime_app);
    Check(empty_shader_packs.Recover(),
          "empty shader tree recovery succeeds without deploying a pack");
    Check(!rs::DirectoryExists(empty_runtime_app.reshade_dir() /
                               L"reshade_shaders" / L"Shaders"),
          "empty shader tree is not seeded on recovery");

    const auto no_presets_root = temp / L"no-presets-runtime";
    rs::AppData no_presets_app(no_presets_root);
    no_presets_app.Load();
    const auto no_presets_game = temp / L"game" / L"NoPresets.exe";
    WriteEmpty(no_presets_game);
    std::string no_presets_error;
    Check(rs::ReShadePresetService::PrepareFirstLaunch(
              no_presets_app, no_presets_game, &no_presets_error),
          "missing preset tree is accepted");
    Check(!rs::DirectoryExists(no_presets_app.reshade_dir() / L"Presets"),
          "missing preset tree is not seeded by the launcher");

    std::string digest =
        "sha256:c6f6d435e0eeda453804fa66083cc3c1d5a2876be6dabf8d9ef11bbb34d80e1e";
    error.clear();
    Check(reshade_launcher::update::detail::TryNormalizeSha256(
              digest, true, digest, error),
          "SHA-256 digest normalization");
    Check(digest ==
              "c6f6d435e0eeda453804fa66083cc3c1d5a2876be6dabf8d9ef11bbb34d80e1e",
          "SHA-256 in-place normalization");

    const auto root_pid_file = temp / L"process-tree-root.pid";
    const auto child_pid_file = temp / L"process-tree-child.pid";
    const std::filesystem::path powershell =
        L"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    const std::wstring script =
        L"$p = Start-Process -FilePath '" + powershell.wstring() +
        L"' -ArgumentList '-NoProfile','-NonInteractive','-Command',"
        L"'Start-Sleep -Seconds 30' -WindowStyle Hidden -PassThru; "
        L"Set-Content -LiteralPath '" +
        child_pid_file.wstring() + L"' -Value $p.Id; Wait-Process -Id $p.Id";
    std::wstring command =
        L"\"" + powershell.wstring() +
        L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" +
        script + L"\"";
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION root_process{};
    Check(CreateProcessW(
              powershell.c_str(), mutable_command.data(), nullptr, nullptr,
              FALSE, 0, nullptr, temp.c_str(), &startup, &root_process) != FALSE,
          "process tree test root starts");
    rs::WriteUtf8Atomic(root_pid_file,
                        std::to_string(root_process.dwProcessId));
    const DWORD child_pid = WaitForPidFile(child_pid_file);
    Check(child_pid != 0, "process tree child PID captured");
    Check(rs::ProcessManager::IsProcessIdPresent(child_pid),
          "process tree child starts");

    Check(TerminateProcess(root_process.hProcess, 1) != FALSE,
          "process tree root exits before cleanup");
    WaitForSingleObject(root_process.hProcess, 5000);
    CloseHandle(root_process.hThread);
    CloseHandle(root_process.hProcess);
    Check(WaitForProcessState(root_process.dwProcessId, false),
          "process tree root is gone");
    Check(rs::ProcessManager::IsProcessIdPresent(child_pid),
          "orphaned child remains before cleanup");

    Check(rs::ProcessManager::TerminateTree(root_process.dwProcessId),
          "orphaned process tree terminated");
    Check(WaitForProcessState(child_pid, false),
          "orphaned child is gone after cleanup");

    const auto job_root_pid_file = temp / L"process-job-root.pid";
    const auto job_child_pid_file = temp / L"process-job-child.pid";
    const std::wstring job_script =
        L"$p = Start-Process -FilePath '" + powershell.wstring() +
        L"' -ArgumentList '-NoProfile','-NonInteractive','-Command',"
        L"'Start-Sleep -Seconds 30' -WindowStyle Hidden -PassThru; "
        L"Set-Content -LiteralPath '" +
        job_child_pid_file.wstring() + L"' -Value $p.Id; Wait-Process -Id $p.Id";
    std::wstring job_command =
        L"\"" + powershell.wstring() +
        L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" +
        job_script + L"\"";
    std::vector<wchar_t> mutable_job_command(job_command.begin(), job_command.end());
    mutable_job_command.push_back(L'\0');
    PROCESS_INFORMATION job_root_process{};
    Check(CreateProcessW(
              powershell.c_str(), mutable_job_command.data(), nullptr, nullptr,
              FALSE, CREATE_SUSPENDED, nullptr, temp.c_str(), &startup,
              &job_root_process) != FALSE,
          "process job root starts suspended");
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    Check(job != nullptr, "process job created");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    Check(SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                  &job_limits, sizeof(job_limits)) != FALSE,
          "process job limits configured");
    Check(AssignProcessToJobObject(job, job_root_process.hProcess) != FALSE,
          "process job root assigned before resume");
    rs::WriteUtf8Atomic(job_root_pid_file,
                        std::to_string(job_root_process.dwProcessId));
    Check(ResumeThread(job_root_process.hThread) != static_cast<DWORD>(-1),
          "process job root resumes");
    CloseHandle(job_root_process.hThread);
    const DWORD job_child_pid = WaitForPidFile(job_child_pid_file);
    Check(job_child_pid != 0, "process job child PID captured");
    Check(rs::ProcessManager::IsProcessIdPresent(job_child_pid),
          "process job child starts");

    Check(TerminateProcess(job_root_process.hProcess, 1) != FALSE,
          "process job root exits before job cleanup");
    WaitForSingleObject(job_root_process.hProcess, 5000);
    Check(WaitForProcessState(job_root_process.dwProcessId, false),
          "process job root is gone");
    Check(rs::ProcessManager::IsProcessIdPresent(job_child_pid),
          "process job child remains after root exit");

    rs::LaunchSession job_session(
        job_root_process.hProcess, job, job_root_process.dwProcessId,
        job_root_process.dwProcessId, {job_child_pid});
    Check(job_session.Valid(), "process job session is valid");
    const auto job_termination_started = std::chrono::steady_clock::now();
    Check(job_session.Terminate(), "process job termination succeeds");
    Check(WaitForProcessState(job_child_pid, false),
          "process job child is gone after termination");
    Check(std::chrono::steady_clock::now() - job_termination_started <
              std::chrono::seconds(1),
          "process job termination completes within one second");

    std::filesystem::remove_all(temp, ec);
    std::cout << "core tests passed\n";
    return 0;
}
