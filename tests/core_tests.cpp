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
      "folder_name": "AzurPromilia",
      "display_name": "蓝色星原",
      "exe_names": ["AzurPromilia.exe"],
      "download_url": "https://example.invalid/AzurPromilia.zip",
      "size": 6,
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
    },
    {
      "folder_name": "ZenlessZoneZero",
      "display_name": "绝区零",
      "exe_names": ["ZenlessZoneZero.exe", "ZenlessZoneZeroBeta.exe"],
      "download_url": "https://example.invalid/ZenlessZoneZero.zip",
      "size": 6,
      "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
    }
  ]
})");
    rs::ConfigManager configs(app);
    const auto game = temp / L"game" / L"AzurPromilia.exe";
    WriteEmpty(game);
    WriteEmpty(temp / L"MOD_loader" / L"AzurPromilia" / L"d3d11.dll");

    const auto builtin = configs.CreateBuiltin(game, true);
    Check(builtin.save_error.empty(), "builtin configuration persisted");
    Check(builtin.data["launch_args"] == "-start=azurpromilia_launcher",
          "Azur Promilia launch arguments");
    Check(builtin.display_name == "蓝色星原", "Azur Promilia display name");
    Check(builtin.data.contains("d3d11_path"), "builtin d3d11 discovery");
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
    Check(azur_loader.folder_name == "AzurPromilia" &&
              azur_loader.display_name == "蓝色星原" &&
              azur_loader.downloadable(),
          "built-in loader metadata resolves");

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
    const auto beta_xxmi = configs.CreateXXMI(
        beta_game, beta_xxmi_exe, false);
    Check(beta_xxmi.save_error.empty(),
          "Zenless Zone Zero Beta XXMI configuration persisted");
    Check(beta_xxmi.data["xxmi_module"] == "ZZMI",
          "Zenless Zone Zero Beta maps to ZZMI");
    Check(beta_xxmi.data["dll_files"].size() == 1,
          "XXMI module DLL is recorded");
    const auto beta_loader = configs.ResolveBuiltinModLoader(beta_game);
    Check(beta_loader.folder_name == "ZenlessZoneZero",
          "Zenless Zone Zero Beta maps to the production loader");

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
             (temp / L"MOD_loader" / L"AzurPromilia").wstring())},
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

    custom["reshade_dll"] = nullptr;
    error.clear();
    const auto no_reshade = processes.BuildInjectionPlan(custom, &error);
    Check(error.empty(), "null ReShade value ignored");
    Check(no_reshade.direct_dlls.size() == 2,
          "null ReShade value does not inject");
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
    const auto full_only_shader =
        shader_root / L"Shaders" / L"FullOnly.fx";
    const auto full_only_texture =
        shader_root / L"Textures" / L"FullOnly.png";
    const auto custom_shader =
        shader_root / L"Shaders" / L"Custom.fx";
    rs::WriteUtf8Atomic(shared_shader, "lite-shared");
    rs::WriteUtf8Atomic(full_only_shader, "full-only-shader");
    rs::WriteUtf8Atomic(full_only_texture, "full-only-texture");
    rs::WriteUtf8Atomic(custom_shader, "custom-shader");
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
    Check(rs::FileExists(shader_root / L"Textures" /
                         L"Unicode - 副本.png"),
          "lite switch copies Unicode shader paths");

    rs::WriteUtf8Atomic(custom_shader, "custom-shader");
    Check(shader_packs.SetMode(rs::ShaderPackManager::Mode::Lite, false,
                               &error),
          "built-in-only lite switch succeeds");
    Check(!rs::FileExists(custom_shader),
          "built-in-only lite switch removes custom shader files");
    Check(rs::ReadUtf8(shared_shader).value_or("") == "lite-shared",
          "built-in-only lite switch deploys the selected pack version");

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
