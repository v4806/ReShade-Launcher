#include "game/game.h"

#include <tlhelp32.h>
#include <shlobj.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <winreg.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "game/shader_dependencies.h"
#include "miniz.h"

namespace rs {
namespace {

constexpr DWORD kCreateSuspended = 0x00000004;
constexpr DWORD kCreateUnicodeEnvironment = 0x00000400;
constexpr DWORD kCreateNoWindow = 0x08000000;

std::string Utf8GenericRelative(const std::filesystem::path& path,
                                const std::filesystem::path& root,
                                std::error_code& ec) {
    const auto relative = std::filesystem::relative(path, root, ec);
    if (ec) return {};
    std::string value = WideToUtf8(relative.wstring());
    std::replace(value.begin(), value.end(), '\\', '/');
    return value;
}

std::vector<DWORD> SnapshotPids() {
    std::vector<DWORD> pids;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return pids;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            pids.push_back(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return pids;
}

std::filesystem::path ProcessPath(HANDLE process) {
    std::wstring buffer(32768, L'\0');
    DWORD size = static_cast<DWORD>(buffer.size());
    if (!QueryFullProcessImageNameW(process, 0, buffer.data(), &size)) {
        return {};
    }
    buffer.resize(size);
    return buffer;
}

bool IsDescendant(DWORD child, DWORD parent) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::unordered_map<DWORD, DWORD> parents;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            parents[entry.th32ProcessID] = entry.th32ParentProcessID;
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    for (int depth = 0; depth < 64 && child != 0; ++depth) {
        if (child == parent) {
            return true;
        }
        const auto it = parents.find(child);
        if (it == parents.end()) {
            break;
        }
        child = it->second;
    }
    return false;
}

std::vector<DWORD> SnapshotProcessTree(DWORD root) {
    std::unordered_map<DWORD, std::vector<DWORD>> children;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return {};
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            children[entry.th32ParentProcessID].push_back(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);

    std::vector<DWORD> result;
    std::vector<DWORD> pending{root};
    std::unordered_set<DWORD> seen{root};
    while (!pending.empty()) {
        const DWORD current = pending.back();
        pending.pop_back();
        result.push_back(current);
        const auto found = children.find(current);
        if (found == children.end()) continue;
        for (DWORD child : found->second) {
            if (seen.insert(child).second) pending.push_back(child);
        }
    }
    return result;
}

void AddUniquePids(std::vector<DWORD>* target,
                   const std::vector<DWORD>& values) {
    if (!target) return;
    for (DWORD pid : values) {
        if (pid != 0 && pid != GetCurrentProcessId() &&
            std::find(target->begin(), target->end(), pid) == target->end()) {
            target->push_back(pid);
        }
    }
}

HANDLE CreateLaunchJob(std::string* error) {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        if (error) {
            *error = "Cannot create process job: " +
                     WideToUtf8(FormatLastError());
        }
        return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits))) {
        if (error) {
            *error = "Cannot configure process job: " +
                     WideToUtf8(FormatLastError());
        }
        CloseHandle(job);
        return nullptr;
    }
    return job;
}

bool AssignToLaunchJob(HANDLE job, HANDLE process, std::string* error) {
    if (!AssignProcessToJobObject(job, process)) {
        if (error) {
            *error = "Cannot add process to job: " +
                     WideToUtf8(FormatLastError());
        }
        return false;
    }
    return true;
}

std::vector<DWORD> QueryJobPids(HANDLE job) {
    constexpr size_t kMaximumPids = 4096;
    constexpr size_t kHeader =
        offsetof(JOBOBJECT_BASIC_PROCESS_ID_LIST, ProcessIdList);
    std::vector<BYTE> buffer(kHeader + sizeof(ULONG_PTR) * kMaximumPids);
    auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer.data());
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, list,
                                   static_cast<DWORD>(buffer.size()), nullptr)) {
        return {};
    }
    const size_t count = std::min<size_t>(list->NumberOfProcessIdsInList,
                                          kMaximumPids);
    std::vector<DWORD> pids;
    pids.reserve(count);
    for (size_t index = 0; index < count; ++index) {
        pids.push_back(static_cast<DWORD>(list->ProcessIdList[index]));
    }
    return pids;
}

enum class ModuleVisibility {
    NotLoaded,
    Loaded,
    Unknown,
};

ModuleVisibility QueryModule(DWORD pid, const std::filesystem::path& file) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return ModuleVisibility::Unknown;
    }
    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    std::error_code ec;
    auto expected_path = std::filesystem::weakly_canonical(file, ec);
    if (ec) expected_path = std::filesystem::absolute(file, ec);
    const auto expected = ToLower(expected_path.wstring());
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (ToLower(entry.szExePath) == expected) {
                CloseHandle(snapshot);
                return ModuleVisibility::Loaded;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    const DWORD enumeration_error = GetLastError();
    CloseHandle(snapshot);
    return enumeration_error == ERROR_NO_MORE_FILES
               ? ModuleVisibility::NotLoaded
               : ModuleVisibility::Unknown;
}

bool ReplaceD3dxTarget(const std::filesystem::path& dll_path,
                       std::wstring_view target_exe,
                       std::vector<std::pair<std::filesystem::path, std::string>>* backups) {
    const auto d3dx = dll_path.parent_path() / L"d3dx.ini";
    auto contents = ReadUtf8(d3dx);
    if (!contents) {
        return true;
    }
    const std::regex target_re(
        R"((^|[\r\n])([ \t]*target[ \t]*=[ \t]*)([^\r\n]*))",
        std::regex_constants::ECMAScript | std::regex_constants::icase);
    std::smatch match;
    if (!std::regex_search(*contents, match, target_re)) {
        return true;
    }
    backups->emplace_back(d3dx, *contents);
    const std::string replacement =
        match.str(1) + match.str(2) + WideToUtf8(target_exe);
    contents->replace(static_cast<size_t>(match.position()),
                      static_cast<size_t>(match.length()), replacement);
    return WriteUtf8Atomic(d3dx, *contents);
}

void RestoreBackups(
    const std::vector<std::pair<std::filesystem::path, std::string>>& backups) {
    for (const auto& [path, contents] : backups) {
        WriteUtf8Atomic(path, contents);
    }
}

std::string EscapeCommand(std::wstring_view value) {
    return WideToUtf8(value);
}

std::filesystem::path KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &raw))) {
        return {};
    }
    std::filesystem::path result(raw);
    CoTaskMemFree(raw);
    return result;
}

bool PathContainsInsensitive(std::wstring_view needle, std::wstring_view haystack) {
    return ToLower(haystack).find(ToLower(needle)) != std::wstring::npos;
}

std::optional<std::pair<std::string, std::string>> ParseIniAssignment(
    std::string_view line) {
    const auto equal = line.find('=');
    if (equal == std::string_view::npos) {
        return std::nullopt;
    }
    std::string key(line.substr(0, equal));
    std::string value(line.substr(equal + 1));
    const auto first = key.find_first_not_of(" \t");
    const auto last = key.find_last_not_of(" \t");
    if (first == std::string::npos) {
        return std::nullopt;
    }
    key = key.substr(first, last - first + 1);
    const auto value_first = value.find_first_not_of(" \t\r\n");
    const auto value_last = value.find_last_not_of(" \t\r\n");
    value = value_first == std::string::npos
                ? std::string{}
                : value.substr(value_first, value_last - value_first + 1);
    return std::make_pair(std::move(key), std::move(value));
}

std::string TrimAscii(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

std::string SetIniValue(std::string_view contents,
                        std::string_view section,
                        std::string_view key,
                        std::string_view value) {
    const std::string eol =
        contents.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";
    std::vector<std::string> lines;
    std::istringstream input{std::string(contents)};
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
    }

    const std::string target_section = ToLower(std::string(section));
    const std::string target_key = ToLower(std::string(key));
    bool in_section = false;
    bool section_found = false;
    bool value_replaced = false;
    size_t insertion_index = std::string::npos;
    for (size_t index = 0; index < lines.size(); ++index) {
        const std::string trimmed = TrimAscii(lines[index]);
        if (trimmed.size() >= 2 && trimmed.front() == '[' &&
            trimmed.back() == ']') {
            in_section =
                ToLower(trimmed.substr(1, trimmed.size() - 2)) ==
                target_section;
            if (in_section) {
                section_found = true;
                insertion_index = index + 1;
            }
            continue;
        }
        if (!in_section) continue;
        insertion_index = index + 1;
        const auto assignment = ParseIniAssignment(lines[index]);
        if (!assignment || ToLower(assignment->first) != target_key) continue;
        lines[index] = std::string(key) + "=" + std::string(value);
        value_replaced = true;
    }

    if (!section_found) {
        lines.insert(lines.begin(), {"[" + std::string(section) + "]",
                                     std::string(key) + "=" +
                                         std::string(value),
                                     ""});
    } else if (!value_replaced) {
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertion_index),
                     std::string(key) + "=" + std::string(value));
    }

    std::string result;
    for (const auto& item : lines) {
        result += item;
        result += eol;
    }
    return result;
}

std::string LastPathComponent(std::string value) {
    std::replace(value.begin(), value.end(), '/', '\\');
    const auto pos = value.rfind('\\');
    return pos == std::string::npos ? value : value.substr(pos + 1);
}

std::string Lower(std::string value) {
    return ToLower(value);
}

std::wstring PathKey(const std::filesystem::path& path) {
    std::error_code ec;
    auto normalized = std::filesystem::weakly_canonical(path, ec);
    if (ec) normalized = path.lexically_normal();
    return ToLower(normalized.wstring());
}

void AppendUniquePath(std::vector<std::filesystem::path>* paths,
                      const std::filesystem::path& path) {
    const auto key = PathKey(path);
    const auto existing =
        std::find_if(paths->begin(), paths->end(),
                     [&](const auto& item) { return PathKey(item) == key; });
    if (existing == paths->end()) paths->push_back(path);
}

bool TerminateProcessTrees(const std::vector<DWORD>& pids) {
    std::set<DWORD> roots;
    for (DWORD pid : pids) {
        if (pid != 0 && pid != GetCurrentProcessId()) roots.insert(pid);
    }
    if (roots.empty()) return true;

    std::set<DWORD> tree;
    for (DWORD root : roots) {
        const auto descendants = SnapshotProcessTree(root);
        tree.insert(root);
        tree.insert(descendants.begin(), descendants.end());
    }
    bool ok = true;
    for (DWORD pid : tree) {
        if (pid == GetCurrentProcessId()) continue;
        HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (process) {
            if (!TerminateProcess(process, 1) &&
                ProcessManager::IsProcessIdPresent(pid)) {
                ok = false;
            }
            CloseHandle(process);
        }
    }
    return ok;
}

}  // namespace

LaunchSession::LaunchSession(LaunchSession&& other) noexcept
    : process(other.process), job(other.job), root_pid(other.root_pid),
      target_pid(other.target_pid),
      extra_pids(std::move(other.extra_pids)) {
    other.process = nullptr;
    other.job = nullptr;
}

LaunchSession& LaunchSession::operator=(LaunchSession&& other) noexcept {
    if (this != &other) {
        Close();
        process = other.process;
        job = other.job;
        root_pid = other.root_pid;
        target_pid = other.target_pid;
        extra_pids = std::move(other.extra_pids);
        other.process = nullptr;
        other.job = nullptr;
    }
    return *this;
}

LaunchSession::~LaunchSession() { Close(); }

void LaunchSession::Close() {
    if (job) {
        CloseHandle(job);
        job = nullptr;
    }
    if (process) {
        CloseHandle(process);
        process = nullptr;
    }
}

bool LaunchSession::Terminate() {
    if (!job) return false;
    return TerminateJobObject(job, 1) != FALSE;
}

Injector::Injector(const std::filesystem::path& dll) {
    module_ = LoadLibraryW(dll.c_str());
    if (!module_) {
        return;
    }
    inject_ = reinterpret_cast<InjectFn>(GetProcAddress(module_, "Inject"));
    hook_ = reinterpret_cast<HookFn>(GetProcAddress(module_, "HookLibraryByPid"));
    unhook_ = reinterpret_cast<UnhookFn>(GetProcAddress(module_, "UnhookLibraryByPid"));
    if (!inject_) {
        FreeLibrary(module_);
        module_ = nullptr;
    }
}

Injector::~Injector() {
    Unhook();
    if (module_) {
        FreeLibrary(module_);
    }
}

bool Injector::Inject(DWORD pid, const std::filesystem::path& dll, int timeout_seconds,
                      std::string* error) {
    if (!inject_) {
        if (error) *error = "3dmloader.dll missing Inject export";
        return false;
    }
    if (inject_(pid, dll.c_str(), timeout_seconds) == 0) {
        return true;
    }
    if (error) *error = "native Inject failed";
    return false;
}

bool Injector::Hook(DWORD pid, const std::filesystem::path& dll, std::string* error) {
    if (!hook_) {
        if (error) *error = "3dmloader.dll missing HookLibraryByPid export";
        return false;
    }
    if (hook_(dll.c_str(), pid, &hook_handle_, &mutex_) == 0) {
        return true;
    }
    if (error) *error = "native HookLibraryByPid failed";
    return false;
}

void Injector::Unhook() {
    if (hook_ && unhook_ && hook_handle_) {
        unhook_(&hook_handle_, &mutex_);
    }
    hook_handle_ = nullptr;
    mutex_ = nullptr;
}

ProcessManager::ProcessManager(const AppData& app) : app_(app) {}

std::filesystem::path ProcessManager::ResolveRuntimeFile(std::wstring_view relative) const {
    return app_.resource_path(relative);
}

InjectionPlan ProcessManager::BuildInjectionPlan(const Json& config,
                                                 std::string* error) const {
    InjectionPlan plan;
    plan.method = Utf8ToWide(ToLower(config.value("injection_method", "direct")));
    if (plan.method != L"direct" && plan.method != L"hook") {
        if (error) *error = "unsupported injection_method";
        return {};
    }
    if (config.contains("reshade_dll") &&
        config["reshade_dll"].is_string() &&
        !config["reshade_dll"].get<std::string>().empty()) {
        AppendUniquePath(&plan.direct_dlls,
                         ResolveRuntimeFile(L"ReShade/ReShade64.dll"));
    }
    const bool has_dll_files =
        config.contains("dll_files") && config["dll_files"].is_array();
    const bool builtin = config.value("mode", "") == "builtin";
    const bool dll_list_authoritative =
        has_dll_files &&
        (!builtin || config.value("dll_list_editable", false));
    if (!dll_list_authoritative && config.contains("d3d11_path") &&
        config["d3d11_path"].is_string()) {
        AppendUniquePath(
            &plan.direct_dlls,
            Utf8ToWide(config["d3d11_path"].get<std::string>()));
    } else if (!dll_list_authoritative && builtin &&
               config.contains("mod_loader_dir") &&
               config["mod_loader_dir"].is_string()) {
        const std::filesystem::path loader_dir =
            Utf8ToWide(config["mod_loader_dir"].get<std::string>());
        const auto fallback = loader_dir / L"d3d11.dll";
        if (!FileExists(fallback)) {
            if (error) {
                *error = "Built-in Mod loader not found: " +
                         WideToUtf8(fallback.wstring());
            }
            return {};
        }
        AppendUniquePath(&plan.direct_dlls, fallback);
    }
    if (has_dll_files) {
        for (const auto& path : config["dll_files"]) {
            if (path.is_string()) {
                AppendUniquePath(&plan.direct_dlls,
                                 Utf8ToWide(path.get<std::string>()));
            }
        }
    }
    plan.uses_reshade =
        std::any_of(plan.direct_dlls.begin(), plan.direct_dlls.end(),
                    [](const auto& dll) {
                        return _wcsicmp(dll.filename().c_str(), L"ReShade64.dll") == 0;
                    });
    for (const auto& dll : plan.direct_dlls) {
        if (!FileExists(dll)) {
            if (error) *error = "DLL not found: " + WideToUtf8(dll.wstring());
            return {};
        }
    }
    if (plan.method == L"hook") {
        if (config.contains("d3d11_path") && config["d3d11_path"].is_string()) {
            plan.hook_dll = Utf8ToWide(config["d3d11_path"].get<std::string>());
        } else {
            const auto candidate =
                std::find_if(plan.direct_dlls.begin(), plan.direct_dlls.end(),
                             [](const auto& path) {
                                 return _wcsicmp(path.filename().c_str(),
                                                 L"d3d11.dll") == 0;
                             });
            if (candidate != plan.direct_dlls.end()) plan.hook_dll = *candidate;
        }
        if (plan.hook_dll.empty()) {
            if (error) *error = "HOOK requires d3d11.dll";
            return {};
        }
        if (!FileExists(plan.hook_dll)) {
            if (error) *error = "HOOK DLL not found";
            return {};
        }
        const auto launch = std::filesystem::weakly_canonical(
            Utf8ToWide(config.value("launch_program", "")));
        const auto target = std::filesystem::weakly_canonical(
            Utf8ToWide(config.value("target_program", "")));
        if (ToLower(launch.wstring()) != ToLower(target.wstring())) {
            if (error) *error = "HOOK requires launch_program == target_program";
            return {};
        }
        const auto hook_key = PathKey(plan.hook_dll);
        plan.direct_dlls.erase(
            std::remove_if(plan.direct_dlls.begin(), plan.direct_dlls.end(),
                           [&](const auto& value) {
                               return PathKey(value) == hook_key;
                           }),
            plan.direct_dlls.end());
    }
    return plan;
}

ProcessManager::ModuleState ProcessManager::WaitForModule(
    DWORD pid, const std::filesystem::path& dll, int timeout_seconds) const {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(timeout_seconds);
    ModuleState last = ModuleState::Unknown;
    while (std::chrono::steady_clock::now() < deadline) {
        switch (QueryModule(pid, dll)) {
            case ModuleVisibility::Loaded:
                return ModuleState::Loaded;
            case ModuleVisibility::NotLoaded:
                last = ModuleState::NotLoaded;
                break;
            case ModuleVisibility::Unknown:
                break;
        }
        Sleep(50);
    }
    switch (QueryModule(pid, dll)) {
        case ModuleVisibility::Loaded:
            return ModuleState::Loaded;
        case ModuleVisibility::NotLoaded:
            return ModuleState::NotLoaded;
        case ModuleVisibility::Unknown:
            return last;
    }
    return last;
}

bool ProcessManager::InjectAndVerify(
    Injector& injector, DWORD pid, const std::vector<std::filesystem::path>& dlls,
    std::string* error, LogCallback log) {
    std::vector<std::filesystem::path> injected;
    for (const auto& dll : dlls) {
        std::string inject_error;
        if (injector.Inject(pid, dll, 15, &inject_error)) {
            injected.push_back(dll);
            if (log) log("Injected: " + WideToUtf8(dll.filename().wstring()));
        } else {
            if (log) log("Injection failed: " + WideToUtf8(dll.wstring()) + " " + inject_error);
            if (error && error->empty()) *error = inject_error;
        }
    }
    for (const auto& dll : injected) {
        const ModuleState state = WaitForModule(pid, dll, 5);
        if (state == ModuleState::Unknown) {
            if (log) {
                log("Module enumeration unavailable after injection: " +
                    WideToUtf8(dll.filename().wstring()));
            }
        } else if (state == ModuleState::NotLoaded) {
            if (error && error->empty()) {
                *error = "module verification failed: " +
                         WideToUtf8(dll.filename().wstring());
            }
        }
    }
    return error == nullptr || error->empty();
}

bool ProcessManager::RunPreLaunch(const Json& config,
                                  const std::filesystem::path& launch_program,
                                  HANDLE job,
                                  std::vector<DWORD>* process_tree,
                                  LogCallback log) const {
    if (process_tree) process_tree->clear();
    const auto command = config.value("pre_launch_command", "");
    if (command.empty()) {
        return true;
    }
    const auto wait = std::clamp(config.value("pre_launch_wait_seconds", 0), 0, 300);
    std::wstring command_line = L"cmd.exe /c " + Utf8ToWide(command);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE,
                        kCreateSuspended | kCreateNoWindow |
                            kCreateUnicodeEnvironment,
                        nullptr,
                        launch_program.parent_path().c_str(), &startup, &process)) {
        if (log) log("Pre-launch command failed: " + WideToUtf8(FormatLastError()));
        return false;
    }
    std::string job_error;
    if (!AssignToLaunchJob(job, process.hProcess, &job_error)) {
        if (log) log("Pre-launch process tracking failed: " + job_error);
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return false;
    }
    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        if (log) log("Cannot resume pre-launch process: " + WideToUtf8(FormatLastError()));
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        return false;
    }

    std::set<DWORD> related;
    const auto collect_until = std::chrono::steady_clock::now() +
                               std::chrono::milliseconds(
                                   std::max(300, wait * 1000));
    while (std::chrono::steady_clock::now() < collect_until) {
        for (DWORD pid : SnapshotProcessTree(process.dwProcessId)) {
            related.insert(pid);
        }
        Sleep(50);
    }

    DWORD exit_code = 0;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    if (process_tree) {
        process_tree->assign(related.begin(), related.end());
    }
    if (exit_code != 0 && exit_code != STILL_ACTIVE) {
        if (log) {
            log("Pre-launch command exited with code " +
                std::to_string(exit_code));
        }
        return false;
    }
    return true;
}

std::optional<DWORD> ProcessManager::WaitForTargetPid(
    DWORD root_pid, const std::filesystem::path& target_program,
    const std::string& game_exe_name, int timeout_seconds,
    const std::set<DWORD>& baseline, LogCallback log,
    std::string* error) const {
    if (error) error->clear();
    const std::wstring target_exe_name = target_program.filename().wstring();
    const std::wstring target_key = PathKey(target_program);
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(std::max(1, timeout_seconds));
    while (std::chrono::steady_clock::now() < deadline) {
        std::vector<std::pair<DWORD, bool>> exact_candidates;
        std::vector<DWORD> descendant_candidates;
        std::vector<DWORD> name_candidates;
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W entry{};
            entry.dwSize = sizeof(entry);
            if (Process32FirstW(snapshot, &entry)) {
                do {
                    if (baseline.contains(entry.th32ProcessID)) {
                        continue;
                    }
                    const bool name_match =
                        _wcsicmp(entry.szExeFile, target_exe_name.c_str()) == 0 ||
                        (!game_exe_name.empty() &&
                         _wcsicmp(entry.szExeFile, Utf8ToWide(game_exe_name).c_str()) == 0);
                    if (!name_match) continue;

                    HANDLE candidate = OpenProcess(
                        PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                        entry.th32ProcessID);
                    std::filesystem::path candidate_path;
                    if (candidate) {
                        candidate_path = ProcessPath(candidate);
                        CloseHandle(candidate);
                    }
                    const bool exact_match =
                        !candidate_path.empty() &&
                        PathKey(candidate_path) == target_key;
                    const bool descendant =
                        IsDescendant(entry.th32ProcessID, root_pid);
                    name_candidates.push_back(entry.th32ProcessID);
                    if (exact_match) {
                        exact_candidates.emplace_back(entry.th32ProcessID,
                                                      descendant);
                    } else if (descendant) {
                        descendant_candidates.push_back(entry.th32ProcessID);
                    }
                } while (Process32NextW(snapshot, &entry));
            }
            CloseHandle(snapshot);
        }

        if (exact_candidates.size() == 1) {
            return exact_candidates.front().first;
        }
        if (descendant_candidates.size() == 1) {
            return descendant_candidates.front();
        }
        if (name_candidates.size() == 1) {
            return name_candidates.front();
        }
        if (exact_candidates.size() > 1 || descendant_candidates.size() > 1 ||
            name_candidates.size() > 1) {
            if (error) {
                *error = "Multiple target processes found for PID chain " +
                         std::to_string(root_pid);
            }
            return std::nullopt;
        }
        if (log) log("Waiting for target process...");
        Sleep(200);
    }
    if (error) *error = "Target process did not start in time";
    return std::nullopt;
}

LaunchResult ProcessManager::Launch(const Json& config, LogCallback log) {
    std::string plan_error;
    const auto plan = BuildInjectionPlan(config, &plan_error);
    if (!plan_error.empty()) {
        return {LaunchSession{}, plan_error};
    }
    const auto injector_path = ResolveRuntimeFile(L"3dmloader.dll");
    if (!FileExists(injector_path)) {
        return {LaunchSession{}, "3dmloader.dll not found"};
    }

    const std::filesystem::path launch_program =
        Utf8ToWide(config.value("launch_program", config.value("game_dir", "")));
    const std::filesystem::path target_program =
        Utf8ToWide(config.value("target_program", config.value("game_dir", "")));
    if (!FileExists(launch_program)) {
        return {LaunchSession{}, "launch_program not found: " +
                                     WideToUtf8(launch_program.wstring())};
    }
    if (plan.uses_reshade) {
        std::string preset_error;
        if (!ReShadePresetService::PrepareFirstLaunch(
                app_, target_program, &preset_error)) {
            return {LaunchSession{}, preset_error};
        }
    }
    std::string job_error;
    HANDLE job = CreateLaunchJob(&job_error);
    if (!job) return {LaunchSession{}, job_error};

    std::vector<DWORD> pre_launch_pids;
    if (!RunPreLaunch(config, launch_program, job, &pre_launch_pids, log)) {
        TerminateJobObject(job, 1);
        TerminateProcessTrees(pre_launch_pids);
        CloseHandle(job);
        return {LaunchSession{}, "pre-launch command failed"};
    }

    const auto baseline_vector = SnapshotPids();
    const std::set<DWORD> baseline(baseline_vector.begin(), baseline_vector.end());

    std::wstring command = L"\"" + launch_program.wstring() + L"\"";
    const auto args = Utf8ToWide(config.value("launch_args", ""));
    if (!args.empty()) {
        command += L" " + args;
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(launch_program.c_str(), command.data(), nullptr, nullptr, FALSE,
                        kCreateSuspended | kCreateUnicodeEnvironment, nullptr,
                        launch_program.parent_path().c_str(), &startup, &process)) {
        TerminateJobObject(job, 1);
        TerminateProcessTrees(pre_launch_pids);
        CloseHandle(job);
        return {LaunchSession{}, "CreateProcessW failed: " +
                                     WideToUtf8(FormatLastError())};
    }
    std::string tracking_error;
    if (!AssignToLaunchJob(job, process.hProcess, &tracking_error)) {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        TerminateJobObject(job, 1);
        CloseHandle(job);
        return {LaunchSession{}, tracking_error};
    }

    Injector injector(injector_path);
    if (!injector.valid()) {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        TerminateJobObject(job, 1);
        TerminateProcessTrees(pre_launch_pids);
        CloseHandle(job);
        return {LaunchSession{}, "failed to load 3dmloader.dll"};
    }

    std::vector<std::pair<std::filesystem::path, std::string>> d3dx_backups;
    std::string injection_error;
    const bool same_exe =
        PathKey(launch_program) == PathKey(target_program);
    std::vector<std::filesystem::path> temporary_target_dlls = plan.direct_dlls;
    if (!plan.hook_dll.empty()) {
        temporary_target_dlls.insert(temporary_target_dlls.begin(), plan.hook_dll);
    }
    for (const auto& dll : temporary_target_dlls) {
        if (_wcsicmp(dll.filename().c_str(), L"d3d11.dll") == 0) {
            if (!ReplaceD3dxTarget(
                    dll, target_program.filename().wstring(),
                    &d3dx_backups)) {
                RestoreBackups(d3dx_backups);
                TerminateProcess(process.hProcess, 1);
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
                TerminateJobObject(job, 1);
                TerminateProcessTrees(pre_launch_pids);
                CloseHandle(job);
                return {LaunchSession{}, "Cannot update d3dx.ini for the target game"};
            }
            break;
        }
    }

    DWORD target_pid = process.dwProcessId;
    if (plan.method == L"hook") {
        if (!same_exe || !injector.Hook(process.dwProcessId, plan.hook_dll, &injection_error)) {
            TerminateProcess(process.hProcess, 1);
            injection_error = injection_error.empty() ? "HOOK requires same executable"
                                                      : injection_error;
        } else {
            ResumeThread(process.hThread);
            const ModuleState hook_state =
                WaitForModule(process.dwProcessId, plan.hook_dll, 10);
            if (hook_state == ModuleState::NotLoaded) {
                injection_error = "Hook module was not loaded";
            } else if (hook_state == ModuleState::Unknown) {
                if (log) {
                    log("Hook module enumeration unavailable after injection: " +
                        WideToUtf8(plan.hook_dll.filename().wstring()));
                }
                InjectAndVerify(injector, process.dwProcessId, plan.direct_dlls,
                                &injection_error, log);
            } else {
                InjectAndVerify(injector, process.dwProcessId, plan.direct_dlls,
                                &injection_error, log);
            }
        }
    } else if (same_exe) {
        ResumeThread(process.hThread);
        InjectAndVerify(injector, process.dwProcessId, plan.direct_dlls,
                        &injection_error, log);
    } else {
        ResumeThread(process.hThread);
        std::string target_error;
        const auto target = WaitForTargetPid(
            process.dwProcessId, target_program,
            config.value("game_exe_name", ""), config.value("process_timeout", 30),
            baseline, log, &target_error);
        if (!target) {
            injection_error = target_error.empty()
                                  ? "target process not found"
                                  : target_error;
        } else {
            target_pid = *target;
            InjectAndVerify(injector, target_pid, plan.direct_dlls, &injection_error, log);
        }
    }

    RestoreBackups(d3dx_backups);
    CloseHandle(process.hThread);
    if (!injection_error.empty()) {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hProcess);
        TerminateJobObject(job, 1);
        if (target_pid != process.dwProcessId) {
            TerminateProcessTrees({target_pid});
        }
        TerminateProcessTrees(pre_launch_pids);
        CloseHandle(job);
        return {LaunchSession{}, injection_error};
    }
    AddUniquePids(&pre_launch_pids, QueryJobPids(job));
    if (log) {
        log("Tracked " + std::to_string(pre_launch_pids.size() + 1) +
            " process IDs in launch job");
    }
    return {LaunchSession(process.hProcess, job, process.dwProcessId, target_pid,
                          std::move(pre_launch_pids)),
            {}};
}

bool ReShadePresetService::PrepareFirstLaunch(
    const AppData& app, const std::filesystem::path& game_program,
    std::string* error) {
    if (error) error->clear();
    const std::wstring game_name = game_program.stem().wstring();
    if (game_name.empty()) {
        if (error) *error = "Cannot determine the game executable name";
        return false;
    }

    const auto presets_root = app.reshade_dir() / L"Presets";
    const auto game_presets = presets_root / game_name;
    if (DirectoryExists(game_presets)) return true;
    if (!DirectoryExists(presets_root)) return true;

    std::vector<std::filesystem::path> preset_files;
    bool has_focus2 = false;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(
             presets_root,
             std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        if (_wcsicmp(it->path().extension().c_str(), L".ini") != 0) continue;
        preset_files.push_back(it->path());
        if (_wcsicmp(it->path().filename().c_str(), L"focus2.ini") == 0) {
            has_focus2 = true;
        }
    }
    if (ec) {
        if (error) {
            *error = "Cannot inspect ReShade presets: " + ec.message();
        }
        return false;
    }
    if (preset_files.empty()) return true;
    if (!has_focus2) {
        if (error) *error = "ReShade preset focus2.ini was not found";
        return false;
    }

    std::filesystem::create_directories(game_presets, ec);
    if (ec) {
        if (error) {
            *error = "Cannot create game preset directory: " + ec.message();
        }
        return false;
    }

    auto remove_partial = [&]() {
        std::error_code ignored;
        std::filesystem::remove_all(game_presets, ignored);
    };
    for (const auto& source : preset_files) {
        const auto destination = game_presets / source.filename();
        std::filesystem::copy_file(source, destination,
                                   std::filesystem::copy_options::none, ec);
        if (ec) {
            remove_partial();
            if (error) {
                *error = "Cannot copy ReShade preset " +
                         WideToUtf8(source.filename().wstring()) + ": " +
                         ec.message();
            }
            return false;
        }
    }

    const auto config_path =
        app.reshade_dir() / L"reshade_config" / (game_name + L".ini");
    const std::string current = ReadUtf8(config_path).value_or("[GENERAL]\r\n");
    const std::string preset_path =
        ".\\Presets\\" + WideToUtf8(game_name) + "\\focus2.ini";
    const std::string updated =
        SetIniValue(current, "GENERAL", "PresetPath", preset_path);
    if (!WriteUtf8Atomic(config_path, updated)) {
        remove_partial();
        if (error) {
            *error = "Cannot update ReShade preset path: " +
                     WideToUtf8(config_path.wstring());
        }
        return false;
    }
    return true;
}

bool ProcessManager::IsRunning(DWORD pid) const {
    if (pid == 0) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    DWORD code = 0;
    const bool running = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return running;
}

bool ProcessManager::IsExecutableRunning(std::wstring_view exe_name) {
    return !FindProcessIdsByName(exe_name).empty();
}

bool ProcessManager::IsProcessIdPresent(DWORD pid) {
    if (pid == 0) return false;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == pid) {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

std::vector<DWORD> ProcessManager::FindProcessIdsByName(
    std::wstring_view exe_name) {
    std::vector<DWORD> found;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return found;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, exe_name.data()) == 0) {
                found.push_back(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
}

DWORD ProcessManager::FindProcessIdByName(std::wstring_view exe_name) {
    const auto matches = FindProcessIdsByName(exe_name);
    return matches.empty() ? 0 : matches.front();
}

DWORD ProcessManager::FindProcessIdByPath(
    const std::filesystem::path& executable) {
    const auto expected = PathKey(executable);
    DWORD found = 0;
    for (DWORD pid : FindProcessIdsByName(
             executable.filename().wstring())) {
        HANDLE process =
            OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) continue;
        const auto path = ProcessPath(process);
        CloseHandle(process);
        if (path.empty() || PathKey(path) != expected) continue;
        if (found != 0) return 0;
        found = pid;
    }
    return found;
}

bool ProcessManager::Terminate(DWORD pid) {
    return TerminateTree(pid);
}

bool ProcessManager::TerminateTree(DWORD pid) {
    return TerminateProcessTrees({pid});
}

bool ProcessManager::TerminateTrees(const std::vector<DWORD>& pids) {
    return TerminateProcessTrees(pids);
}

struct WindowSearch {
    DWORD pid;
    HWND window;
    LONGLONG area;
};

bool IsConsoleWindow(HWND window) {
    wchar_t class_name[256]{};
    if (!GetClassNameW(window, class_name, 256)) return false;
    return _wcsicmp(class_name, L"ConsoleWindowClass") == 0 ||
           _wcsicmp(class_name, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0;
}

BOOL CALLBACK EnumWindowProc(HWND window, LPARAM param) {
    auto* search = reinterpret_cast<WindowSearch*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != search->pid || !IsWindowVisible(window) ||
        GetWindow(window, GW_OWNER) != nullptr) {
        return TRUE;
    }
    if (IsConsoleWindow(window)) return TRUE;

    RECT rect{};
    if (!GetWindowRect(window, &rect)) return TRUE;
    const LONGLONG width = rect.right - rect.left;
    const LONGLONG height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) return TRUE;

    const LONGLONG area = width * height;
    if (area > search->area) {
        search->window = window;
        search->area = area;
    }
    return TRUE;
}

DWORD ProcessManager::FindMainWindowPid(DWORD pid) {
    WindowSearch search{pid, nullptr, 0};
    EnumWindows(EnumWindowProc, reinterpret_cast<LPARAM>(&search));
    return search.window ? pid : 0;
}

void ProcessManager::CenterWindowsForPid(DWORD pid, int duration_seconds,
                                         std::atomic_bool* stop) {
    const auto duration =
        std::chrono::seconds(std::clamp(duration_seconds, 5, 120));
    HWND target_window = nullptr;
    std::optional<std::chrono::steady_clock::time_point> end;
    while (!(stop && stop->load())) {
        if (!IsProcessIdPresent(pid)) break;

        WindowSearch search{pid, nullptr, 0};
        EnumWindows(EnumWindowProc, reinterpret_cast<LPARAM>(&search));
        if (search.window) {
            RECT rect{};
            if (GetWindowRect(search.window, &rect)) {
                if (search.window != target_window) {
                    target_window = search.window;
                    end = std::chrono::steady_clock::now() + duration;
                }
                MONITORINFO monitor_info{sizeof(monitor_info)};
                const HMONITOR monitor =
                    MonitorFromWindow(search.window, MONITOR_DEFAULTTONEAREST);
                if (GetMonitorInfoW(monitor, &monitor_info)) {
                    const RECT& bounds = monitor_info.rcMonitor;
                    const int width = rect.right - rect.left;
                    const int height = rect.bottom - rect.top;
                    const int x =
                        bounds.left + (bounds.right - bounds.left - width) / 2;
                    const int y =
                        bounds.top + (bounds.bottom - bounds.top - height) / 2;
                    SetWindowPos(search.window, nullptr, x, y, 0, 0,
                                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
        }
        if (end && std::chrono::steady_clock::now() >= *end) break;
        Sleep(500);
    }
}

namespace {

bool SafeArchivePath(std::string_view raw, std::filesystem::path* relative) {
    if (!relative || raw.empty() || raw.find('\0') != std::string_view::npos) {
        return false;
    }
    const std::wstring wide = Utf8ToWide(raw);
    if (wide.empty()) return false;
    std::filesystem::path value(wide);
    if (value.is_absolute() || value.has_root_name() ||
        value.has_root_directory()) {
        return false;
    }
    value = value.lexically_normal();
    if (value.empty() || value == L".") return false;
    for (const auto& part : value) {
        if (part == L"..") return false;
    }
    *relative = std::move(value);
    return true;
}

}  // namespace

bool ModLoaderManager::InstallArchive(const std::filesystem::path& archive_path,
                                      std::string_view folder_name,
                                      std::string* error) const {
    if (error) error->clear();
    if (!FileExists(archive_path) || folder_name.empty()) {
        if (error) *error = "Mod loader archive is missing.";
        return false;
    }

    const auto target =
        app_.mod_loader_dir() / Utf8ToWide(std::string(folder_name));
    const auto staging =
        app_.mod_loader_dir() /
        Utf8ToWide(std::string(folder_name) + "-stage-" +
                   std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(staging, ec);
    std::filesystem::create_directories(staging, ec);
    if (ec) {
        if (error) *error = "Cannot create the Mod loader staging directory.";
        return false;
    }

    mz_zip_archive zip{};
    bool ok = mz_zip_reader_init_file(
        &zip, WideToUtf8(archive_path.wstring()).c_str(), 0);
    if (!ok) {
        std::filesystem::remove_all(staging, ec);
        if (error) *error = "Cannot open the Mod loader archive.";
        return false;
    }

    const mz_uint file_count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint index = 0; index < file_count; ++index) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, index, &stat)) {
            ok = false;
            break;
        }
        std::filesystem::path relative;
        if (!SafeArchivePath(stat.m_filename, &relative)) {
            ok = false;
            break;
        }
        if (mz_zip_reader_is_file_a_directory(&zip, index)) {
            std::filesystem::create_directories(staging / relative, ec);
            if (ec) {
                ok = false;
                break;
            }
            continue;
        }
        const auto destination = staging / relative;
        std::filesystem::create_directories(destination.parent_path(), ec);
        if (ec ||
            !mz_zip_reader_extract_to_file(
                &zip, index, WideToUtf8(destination.wstring()).c_str(), 0)) {
            ok = false;
            break;
        }
    }
    mz_zip_reader_end(&zip);
    if (!ok || !FileExists(staging / L"d3d11.dll")) {
        std::filesystem::remove_all(staging, ec);
        if (error) {
            *error = "The Mod loader archive is invalid or incomplete.";
        }
        return false;
    }

    std::filesystem::create_directories(target, ec);
    if (!ec) {
        std::filesystem::copy(
            staging, target,
            std::filesystem::copy_options::recursive |
                std::filesystem::copy_options::overwrite_existing,
            ec);
    }
    std::filesystem::remove_all(staging, ec);
    if (ec || !FileExists(target / L"d3d11.dll")) {
        if (error) *error = "Cannot install the downloaded Mod loader.";
        return false;
    }
    return true;
}

bool ShortcutService::Create(std::string_view display_name, std::string_view config_file,
                             const std::filesystem::path& game_exe) {
    const auto desktop = KnownFolder(FOLDERID_Desktop);
    if (desktop.empty()) return false;
    const auto shortcut_path =
        desktop / (L"ReShade " + Utf8ToWide(display_name) + L".lnk");
    IShellLinkW* shell_link = nullptr;
    IPersistFile* persist = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&shell_link)))) {
        shell_link->SetPath(ExecutablePath().c_str());
        shell_link->SetArguments((L"\"" + Utf8ToWide(config_file) + L".json\"").c_str());
        shell_link->SetWorkingDirectory(ExecutableDirectory().c_str());
        if (FileExists(game_exe)) {
            shell_link->SetIconLocation(game_exe.c_str(), 0);
        }
        ok = SUCCEEDED(shell_link->QueryInterface(IID_PPV_ARGS(&persist))) &&
             SUCCEEDED(persist->Save(shortcut_path.c_str(), TRUE));
    }
    if (persist) persist->Release();
    if (shell_link) shell_link->Release();
    return ok;
}

ModPresetResult ModPresetService::Apply(
    const std::filesystem::path& d3dx_user_ini,
    const std::filesystem::path& mods_directory,
    std::function<void(const std::string&)> progress) {
    ModPresetResult result;
    auto add_log = [&](const std::string& text) {
        result.log.push_back(text);
        if (progress) {
            try {
                progress(text);
            } catch (...) {
                // A progress sink must not abort the file transaction.
            }
        }
    };
    add_log("d3dx_user.ini: " + WideToUtf8(d3dx_user_ini.wstring()));
    add_log("Mods: " + WideToUtf8(mods_directory.wstring()));
    if (!DirectoryExists(mods_directory)) {
        result.fatal_error = "Mods folder does not exist";
        add_log(result.fatal_error);
        return result;
    }
    const auto d3dx_contents = ReadUtf8(d3dx_user_ini);
    if (!d3dx_contents) {
        result.fatal_error = "d3dx_user.ini not found";
        add_log(result.fatal_error);
        return result;
    }
    std::vector<std::string> d3dx_lines;
    std::istringstream d3dx_stream(*d3dx_contents);
    std::string line;
    while (std::getline(d3dx_stream, line)) {
        d3dx_lines.push_back(line);
    }
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> index;
    for (const auto& source : d3dx_lines) {
        const auto parsed = ParseIniAssignment(source);
        if (!parsed) continue;
        auto path = parsed->first;
        std::replace(path.begin(), path.end(), '/', '\\');
        const auto ini_end = Lower(path).rfind(".ini");
        if (ini_end == std::string::npos) continue;
        const std::string ini_path = path.substr(0, ini_end + 4);
        std::vector<std::string> parts;
        std::istringstream path_stream(ini_path);
        std::string part;
        while (std::getline(path_stream, part, '\\')) {
            if (!part.empty()) parts.push_back(part);
        }
        for (size_t count = 1; count <= parts.size() && count <= 4; ++count) {
            std::string suffix;
            for (size_t i = parts.size() - count; i < parts.size(); ++i) {
                if (!suffix.empty()) suffix += '\\';
                suffix += parts[i];
            }
            index[Lower(suffix)].push_back(*parsed);
        }
    }
    add_log("d3dx parameter keys: " + std::to_string(index.size()));

    std::error_code ec;
    std::filesystem::recursive_directory_iterator iterator(
        mods_directory, std::filesystem::directory_options::skip_permission_denied,
        ec);
    if (ec) {
        result.fatal_error = "Cannot scan Mods folder: " + ec.message();
        add_log(result.fatal_error);
        return result;
    }
    while (iterator != std::filesystem::recursive_directory_iterator()) {
        if (ec) {
            add_log("Directory scan warning: " + ec.message());
            ++result.failed_files;
            ec.clear();
        }
        const auto entry = *iterator;
        const auto next = [&] {
            iterator.increment(ec);
        };
        if (!entry.is_regular_file(ec) ||
            ToLower(entry.path().extension().string()) != ".ini") {
            if (ec) {
                add_log(
                    "Cannot inspect " +
                    WideToUtf8(entry.path().filename().wstring()) + ": " +
                    ec.message());
                ++result.failed_files;
                ec.clear();
            }
            next();
            continue;
        }
        ++result.scanned_files;
        auto contents = ReadUtf8(entry.path());
        if (!contents) {
            ++result.failed_files;
            add_log("Cannot read " +
                    WideToUtf8(entry.path().filename().wstring()));
            next();
            continue;
        }
        std::string namespace_value;
        {
            std::istringstream stream(*contents);
            while (std::getline(stream, line)) {
                const auto parsed = ParseIniAssignment(line);
                if (parsed && Lower(parsed->first) == "namespace") {
                    namespace_value = parsed->second;
                    break;
                }
            }
        }
        std::string keyword = namespace_value;
        if (keyword.empty()) {
            std::error_code relative_error;
            const auto relative =
                std::filesystem::relative(entry.path(), mods_directory, relative_error);
            keyword = relative_error ? entry.path().filename().string()
                                     : relative.generic_string();
        }
        std::replace(keyword.begin(), keyword.end(), '/', '\\');
        const std::string normalized_keyword = Lower(keyword);
        std::unordered_map<std::string, std::pair<std::string, std::string>> params;
        auto index_it = index.end();
        std::vector<std::string> keyword_parts;
        {
            std::istringstream keyword_stream(keyword);
            std::string part;
            while (std::getline(keyword_stream, part, '\\')) {
                if (!part.empty()) keyword_parts.push_back(part);
            }
        }
        for (size_t count = keyword_parts.size(); count > 0; --count) {
            std::string suffix;
            for (size_t i = keyword_parts.size() - count; i < keyword_parts.size(); ++i) {
                if (!suffix.empty()) suffix += '\\';
                suffix += keyword_parts[i];
            }
            index_it = index.find(Lower(suffix));
            if (index_it != index.end()) break;
        }
        if (index_it != index.end()) {
            for (const auto& [path, value] : index_it->second) {
                params[Lower(LastPathComponent(path))] =
                    {LastPathComponent(path), value};
            }
        } else {
            for (const auto& source : d3dx_lines) {
                if (Lower(source).find(normalized_keyword) != std::string::npos) {
                    if (const auto parsed = ParseIniAssignment(source)) {
                        params[Lower(LastPathComponent(parsed->first))] =
                            {LastPathComponent(parsed->first), parsed->second};
                    }
                }
            }
        }
        if (params.empty()) {
            ++result.failed_files;
            add_log(
                "No matching d3dx parameters: " +
                WideToUtf8(entry.path().filename().wstring()));
            next();
            continue;
        }

        std::istringstream input(*contents);
        std::ostringstream output;
        bool in_constants = false;
        size_t changed = 0;
        while (std::getline(input, line)) {
            std::string stripped = line;
            const auto first = stripped.find_first_not_of(" \t");
            const auto last = stripped.find_last_not_of(" \t\r");
            stripped = first == std::string::npos ? "" : stripped.substr(first, last - first + 1);
            if (!stripped.empty() && stripped.front() == '[' && stripped.back() == ']') {
                in_constants = Lower(stripped.substr(1, stripped.size() - 2)) == "constants";
            }
            std::regex variable(R"(\$(\w+))");
            std::smatch match;
            if (in_constants && std::regex_search(line, match, variable)) {
                const std::string name = Lower(match[1].str());
                auto param_it = params.find(name);
                if (param_it == params.end()) {
                    for (const auto& [key, value] : params) {
                        if (key.find(name) != std::string::npos ||
                            name.find(key) != std::string::npos) {
                            param_it = params.find(key);
                            break;
                        }
                    }
                }
                if (param_it != params.end()) {
                    const auto parameter_equals =
                        line.find('=', match.position() + match.length());
                    std::string old_value;
                    if (parameter_equals != std::string::npos) {
                        const auto value_begin =
                            line.find_first_not_of(" \t", parameter_equals + 1);
                        const auto comment_begin =
                            line.find(';', parameter_equals + 1);
                        if (value_begin != std::string::npos &&
                            (comment_begin == std::string::npos ||
                             value_begin < comment_begin)) {
                            const auto value_end =
                                comment_begin == std::string::npos
                                    ? line.find_last_not_of(" \t\r")
                                    : line.find_last_not_of(
                                          " \t\r", comment_begin - 1);
                            if (value_end != std::string::npos &&
                                value_begin <= value_end) {
                                old_value = line.substr(
                                    value_begin, value_end - value_begin + 1);
                            }
                        }
                    }
                    const auto equals = line.find('=', match.position() + match.length());
                    const auto comment = equals == std::string::npos
                                             ? std::string{}
                                             : [&] {
                                                   const auto semi = line.find(';', equals + 1);
                                                   return semi == std::string::npos
                                                              ? std::string{}
                                                              : line.substr(semi);
                                               }();
                    line = line.substr(0, match.position() + match.length()) + " = " +
                           param_it->second.second + comment;
                    add_log(
                        WideToUtf8(entry.path().filename().wstring()) + ": $" +
                        match[1].str() + " \"" + old_value + "\" -> \"" +
                        param_it->second.second + "\"");
                    ++changed;
                }
            }
            output << line << '\n';
        }
        if (changed == 0) {
                    add_log(
                WideToUtf8(entry.path().filename().wstring()) +
                ": no changes");
        } else if (WriteUtf8Atomic(entry.path(), output.str())) {
            ++result.updated_files;
            add_log(
                WideToUtf8(entry.path().filename().wstring()) + ": " +
                std::to_string(changed) + " values");
        } else {
            ++result.failed_files;
            add_log(
                "Cannot write " +
                WideToUtf8(entry.path().filename().wstring()));
        }
        next();
    }
    add_log(
        "Completed: updated=" + std::to_string(result.updated_files) +
        ", scanned=" + std::to_string(result.scanned_files) +
        ", failed=" + std::to_string(result.failed_files));
    return result;
}

namespace {

constexpr auto kQuickScanBudget = std::chrono::milliseconds(300);
constexpr size_t kQuickScanMaxEntries = 4096;
constexpr int kQuickGamesMaxDepth = 2;

struct QuickScanContext {
    explicit QuickScanContext(std::atomic_bool* stop)
        : deadline(std::chrono::steady_clock::now() + kQuickScanBudget), cancel(stop) {}

    bool Continue() {
        if (cancel && cancel->load()) return false;
        if (visited >= kQuickScanMaxEntries) return false;
        return std::chrono::steady_clock::now() < deadline;
    }

    std::chrono::steady_clock::time_point deadline;
    std::atomic_bool* cancel = nullptr;
    size_t visited = 0;
};

bool IsSkippedDirectory(const std::filesystem::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return true;
    }

    const std::wstring name = ToLower(path.filename().wstring());
    static constexpr std::wstring_view kSkippedNames[] = {
        L"$recycle.bin",       L"system volume information", L"windows",
        L"programdata",        L"recovery",                 L"boot",
        L"system32",           L"syswow64",                 L"winsxs",
        L"appdata",            L"application data",          L"local settings",
        L"temp",               L"tmp",                       L"node_modules",
        L".git",               L".svn",                      L"cache",
        L"logs",               L"backups",                   L"shadercache",
        L"mods",
    };
    for (const auto skipped : kSkippedNames) {
        if (name == skipped) return true;
    }
    return name.starts_with(L"frameanalysis-");
}

std::optional<std::filesystem::path> CheckTargetFile(
    const std::filesystem::path& candidate, const std::wstring& target_exe) {
    if (!FileExists(candidate) ||
        _wcsicmp(candidate.filename().c_str(), target_exe.c_str()) != 0) {
        return std::nullopt;
    }
    return candidate;
}

std::optional<std::filesystem::path> CheckTargetFolder(
    const std::filesystem::path& folder, const std::wstring& target_exe) {
    if (folder.empty()) return std::nullopt;
    if (_wcsicmp(folder.filename().c_str(), target_exe.c_str()) == 0) {
        return CheckTargetFile(folder, target_exe);
    }
    return CheckTargetFile(folder / target_exe, target_exe);
}

std::filesystem::path XxmiRootFromExe(const std::filesystem::path& xxmi_exe) {
    if (xxmi_exe.empty()) return {};
    auto current = xxmi_exe.parent_path();
    for (int depth = 0; depth < 5 && !current.empty(); ++depth) {
        if (FileExists(current / L"XXMI Launcher Config.json") ||
            DirectoryExists(current / L"Resources")) {
            return current;
        }
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    return xxmi_exe.parent_path().parent_path().parent_path();
}

std::optional<std::filesystem::path> FindD3dxLaunch(
    const std::filesystem::path& ini_path, const std::wstring& target_exe) {
    const auto contents = ReadUtf8(ini_path);
    if (!contents) return std::nullopt;

    std::istringstream stream(*contents);
    std::string line;
    while (std::getline(stream, line)) {
        const auto parsed = ParseIniAssignment(line);
        if (!parsed || Lower(parsed->first) != "launch") continue;

        std::string value = parsed->second;
        if (value.size() >= 2 &&
            ((value.front() == '"' && value.back() == '"') ||
             (value.front() == '\'' && value.back() == '\''))) {
            value = value.substr(1, value.size() - 2);
        }
        if (value.empty() || value.find('%') != std::string::npos ||
            value.find('$') != std::string::npos) {
            continue;
        }

        std::filesystem::path launch = Utf8ToWide(value);
        if (launch.is_relative()) launch = ini_path.parent_path() / launch;
        if (auto found = CheckTargetFile(launch.lexically_normal(), target_exe)) {
            return found;
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> FindInBoundedDirectory(
    const std::filesystem::path& directory, const std::wstring& target_exe, int depth,
    QuickScanContext* scan) {
    if (!scan->Continue() || depth > kQuickGamesMaxDepth ||
        IsSkippedDirectory(directory)) {
        return std::nullopt;
    }
    if (auto found = CheckTargetFolder(directory, target_exe)) return found;

    std::error_code ec;
    for (std::filesystem::directory_iterator it(
             directory, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (!scan->Continue()) return std::nullopt;
        ++scan->visited;

        if (it->is_regular_file(ec)) {
            if (_wcsicmp(it->path().filename().c_str(), target_exe.c_str()) == 0) {
                return it->path();
            }
        } else if (it->is_directory(ec)) {
            if (depth < kQuickGamesMaxDepth) {
                if (auto found =
                        FindInBoundedDirectory(it->path(), target_exe, depth + 1, scan)) {
                    return found;
                }
            }
        }
        if (ec) ec.clear();
    }
    return std::nullopt;
}

void AppendKnownRelativeDirectories(const std::wstring& target_exe,
                                    std::vector<std::wstring>* directories) {
    const std::wstring stem = std::filesystem::path(target_exe).stem().wstring();
    if (_wcsicmp(target_exe.c_str(), L"ZenlessZoneZero.exe") == 0) {
        directories->insert(directories->end(), {
            L"Program Files\\HoYoPlay\\games\\ZenlessZoneZero\\Game",
            L"Program Files (x86)\\HoYoPlay\\games\\ZenlessZoneZero\\Game",
            L"Program Files\\miHoYo Launcher\\games\\ZenlessZoneZero Game",
            L"game\\ZenlessZoneZero Game",
            L"Games\\ZenlessZoneZero Game",
            L"Games\\ZenlessZoneZero\\Game",
            L"ZenlessZoneZero Game",
            L"ZenlessZoneZero\\Game",
        });
    } else if (_wcsicmp(target_exe.c_str(), L"GenshinImpact.exe") == 0 ||
               _wcsicmp(target_exe.c_str(), L"YuanShen.exe") == 0) {
        directories->insert(directories->end(), {
            L"Program Files\\Genshin Impact\\Genshin Impact Game",
            L"Program Files (x86)\\Genshin Impact\\Genshin Impact Game",
            L"Program Files\\HoYoverse\\Genshin Impact\\Genshin Impact Game",
            L"Program Files\\miHoYo Launcher\\games\\Genshin Impact Game",
            L"game\\Genshin Impact Game",
            L"Games\\Genshin Impact\\Genshin Impact Game",
            L"Genshin Impact\\Genshin Impact Game",
        });
    } else if (_wcsicmp(target_exe.c_str(), L"StarRail.exe") == 0) {
        directories->insert(directories->end(), {
            L"Program Files\\Star Rail\\Game",
            L"Program Files (x86)\\Star Rail\\Game",
            L"Program Files\\HoYoverse\\Star Rail\\Game",
            L"Program Files\\miHoYo Launcher\\games\\Star Rail Game",
            L"game\\Star Rail Game",
            L"Games\\Star Rail\\Game",
            L"Star Rail Game",
        });
    } else if (_wcsicmp(target_exe.c_str(), L"BH3.exe") == 0) {
        directories->insert(directories->end(), {
            L"Program Files\\崩坏3\\Games",
            L"Program Files\\Honkai Impact 3\\Games",
            L"Program Files\\miHoYo Launcher\\games\\Honkai Impact 3rd Game",
            L"game\\Honkai Impact 3rd Game",
            L"Games\\崩坏3\\Games",
        });
    } else if (_wcsicmp(target_exe.c_str(), L"Client-Win64-Shipping.exe") == 0) {
        directories->insert(directories->end(), {
            L"Program Files\\Wuthering Waves\\Wuthering Waves Game\\Client\\Binaries\\Win64",
            L"Program Files (x86)\\Wuthering Waves\\Wuthering Waves Game\\Client\\Binaries\\Win64",
            L"game\\Wuthering Waves\\Wuthering Waves Game\\Client\\Binaries\\Win64",
            L"Games\\Wuthering Waves\\Wuthering Waves Game\\Client\\Binaries\\Win64",
        });
    } else if (_wcsicmp(target_exe.c_str(), L"Endfield.exe") == 0) {
        directories->insert(directories->end(), {
            L"Program Files\\ArknightsEndfield",
            L"Program Files\\Hypergryph Launcher\\games\\Endfield Game",
            L"game\\Endfield Game",
            L"Games\\ArknightsEndfield",
            L"明日方舟终末地",
        });
    }

    if (!stem.empty()) {
        directories->push_back(L"game\\" + stem);
        directories->push_back(L"Games\\" + stem);
        directories->push_back(stem);
    }
}

std::optional<std::filesystem::path> FindQuickCandidates(
    std::wstring_view exe_name, std::wstring_view xxmi_exe, std::atomic_bool* cancel) {
    if (exe_name.empty() || exe_name.find_first_of(L"\\/") != std::wstring_view::npos) {
        return std::nullopt;
    }

    const std::wstring target_exe(exe_name);
    QuickScanContext scan(cancel);
    const std::filesystem::path xxmi_root =
        xxmi_exe.empty() ? std::filesystem::path{} : XxmiRootFromExe(std::filesystem::path(xxmi_exe));

    if (!xxmi_root.empty() && scan.Continue()) {
        if (const auto config = ReadJson(xxmi_root / L"XXMI Launcher Config.json");
            config && config->contains("Importers") && (*config)["Importers"].is_object()) {
            for (const auto& [name, importer_entry] : (*config)["Importers"].items()) {
                (void)name;
                if (!scan.Continue() || !importer_entry.is_object() ||
                    !importer_entry.contains("Importer") ||
                    !importer_entry["Importer"].is_object()) {
                    continue;
                }
                const auto& importer = importer_entry["Importer"];
                for (const char* key : {"game_folder", "launcher_folder"}) {
                    if (!importer.contains(key) || !importer[key].is_string()) continue;
                    const std::string value = importer[key].get<std::string>();
                    if (value.empty()) continue;
                    if (auto found =
                            CheckTargetFolder(Utf8ToWide(value), target_exe)) {
                        return found;
                    }
                }
            }
        }

        static constexpr std::wstring_view kKnownModules[] = {
            L"ZZMI", L"GIMI", L"SRMI", L"WWMI", L"EFMI", L"HIMI", L"APMI", L"JASM",
        };
        for (const auto module : kKnownModules) {
            if (!scan.Continue()) return std::nullopt;
            if (auto found = FindD3dxLaunch(
                    xxmi_root / module / L"d3dx.ini", target_exe)) {
                return found;
            }
        }
    }

    std::vector<std::filesystem::path> drive_roots;
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((drives & (1u << (letter - L'A'))) == 0 || !scan.Continue()) continue;
        std::wstring root_text = {letter, L':', L'\\'};
        const UINT type = GetDriveTypeW(root_text.c_str());
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        drive_roots.emplace_back(root_text);
    }

    std::vector<std::wstring> relative_directories;
    AppendKnownRelativeDirectories(target_exe, &relative_directories);
    for (const auto& drive : drive_roots) {
        for (const auto& relative : relative_directories) {
            if (!scan.Continue()) return std::nullopt;
            if (auto found = CheckTargetFolder(drive / relative, target_exe)) {
                return found;
            }
        }
    }

    std::vector<std::filesystem::path> data_roots = {
        KnownFolder(FOLDERID_Profile),
        KnownFolder(FOLDERID_Public),
        KnownFolder(FOLDERID_LocalAppData),
    };
    for (const auto& root : data_roots) {
        if (root.empty() || !scan.Continue()) continue;
        for (const auto& relative : relative_directories) {
            if (!scan.Continue()) return std::nullopt;
            if (auto found = CheckTargetFolder(root / relative, target_exe)) {
                return found;
            }
        }
    }

    std::vector<std::filesystem::path> games_roots;
    for (const auto& drive : drive_roots) {
        games_roots.push_back(drive / L"Games");
        games_roots.push_back(drive / L"Game");
        games_roots.push_back(drive / L"game");
        games_roots.push_back(drive / L"游戏");
    }
    const auto profile = KnownFolder(FOLDERID_Profile);
    const auto public_documents = KnownFolder(FOLDERID_Public);
    if (!profile.empty()) games_roots.push_back(profile / L"Games");
    if (!public_documents.empty()) games_roots.push_back(public_documents / L"Games");

    if (!xxmi_root.empty()) {
        const auto sibling_root = xxmi_root.parent_path();
        const std::wstring sibling_name = ToLower(sibling_root.filename().wstring());
        if (sibling_name == L"game" || sibling_name == L"games" ||
            sibling_name == L"游戏") {
            games_roots.push_back(sibling_root);
        }
    }

    std::set<std::wstring> scanned_roots;
    for (const auto& root : games_roots) {
        if (!scan.Continue()) return std::nullopt;
        const std::wstring key = ToLower(root.lexically_normal().wstring());
        if (key.empty() || !scanned_roots.insert(key).second) continue;
        if (auto found =
                FindInBoundedDirectory(root, target_exe, 0, &scan)) {
            return found;
        }
    }
    return std::nullopt;
}

const XXMIModuleDefinition* FindModuleDefinition(
    const std::vector<XXMIModuleDefinition>& modules, std::wstring_view module) {
    const auto value = ToLower(module);
    for (const auto& definition : modules) {
        if (ToLower(Utf8ToWide(definition.module)) == value) return &definition;
    }
    return nullptr;
}

void AddCandidate(const std::vector<XXMIModuleDefinition>& modules,
                  const std::filesystem::path& selected,
                  const std::filesystem::path& xxmi_exe,
                  std::string_view source,
                  std::vector<XXMIGameCandidate>* candidates) {
    const auto info = ResolveXXMIPrograms(modules, selected, xxmi_exe);
    if (!info) return;
    if (const auto* definition = FindModuleDefinition(modules, Utf8ToWide(info->module))) {
        if (!definition->required_game_directories.empty()) {
            bool has_all_required_directories = true;
            for (const auto& directory : definition->required_game_directories) {
                if (!DirectoryExists(info->game_root / directory)) {
                    has_all_required_directories = false;
                    break;
                }
            }
            if (!has_all_required_directories) return;
        }
    }
    const auto key = ToLower(info->target_program.wstring());
    for (const auto& existing : *candidates) {
        if (ToLower(existing.target_program.wstring()) == key) return;
    }
    candidates->push_back({info->module, info->game_root, info->launch_program,
                           info->target_program, std::string(source)});
}

void AddFolderCandidates(const std::vector<XXMIModuleDefinition>& modules,
                         std::wstring_view module,
                         const std::filesystem::path& folder,
                         const std::filesystem::path& xxmi_exe,
                         std::string_view source,
                         std::vector<XXMIGameCandidate>* candidates) {
    const auto* definition = FindModuleDefinition(modules, module);
    if (!definition || folder.empty() || !DirectoryExists(folder)) return;
    std::vector<std::wstring> names = definition->game_exe_names;
    names.insert(names.end(), definition->process_exe_names.begin(),
                 definition->process_exe_names.end());
    names.insert(names.end(), definition->launcher_exe_names.begin(),
                 definition->launcher_exe_names.end());
    for (const auto& name : names) {
        AddCandidate(modules, folder / name, xxmi_exe, source, candidates);
    }
    for (const auto& relative : definition->process_exe_rel_paths) {
        for (const auto& name : definition->process_exe_names) {
            AddCandidate(modules, folder / relative / name, xxmi_exe, source,
                         candidates);
        }
    }
}

std::vector<std::filesystem::path> ExtractExecutablePaths(std::string_view text) {
    std::vector<std::filesystem::path> result;
    std::set<std::wstring> seen;
    for (size_t index = 0; index + 2 < text.size(); ++index) {
        if (!std::isalpha(static_cast<unsigned char>(text[index])) ||
            text[index + 1] != ':' ||
            (text[index + 2] != '\\' && text[index + 2] != '/')) {
            continue;
        }
        size_t end = text.find(".exe", index + 3);
        if (end == std::string_view::npos) continue;
        end += 4;
        const std::string value(text.substr(index, end - index));
        const auto path = std::filesystem::path(Utf8ToWide(value)).lexically_normal();
        if (!FileExists(path)) continue;
        const auto key = ToLower(path.wstring());
        if (seen.insert(key).second) result.push_back(path);
        index = end - 1;
    }
    return result;
}

}  // namespace

namespace {

void CollectConfigCandidates(const std::vector<XXMIModuleDefinition>& modules,
                             std::wstring_view module,
                             const std::filesystem::path& xxmi_exe,
                             std::vector<XXMIGameCandidate>* candidates) {
    const auto root = XxmiRootFromExe(xxmi_exe);
    if (root.empty()) return;
    const auto config = ReadJson(root / L"XXMI Launcher Config.json");
    if (!config || !config->contains("Importers") ||
        !(*config)["Importers"].is_object()) return;
    const auto& importers = (*config)["Importers"];
    const auto it = importers.find(WideToUtf8(module));
    if (it == importers.end() || !it->is_object() || !it->contains("Importer") ||
        !(*it)["Importer"].is_object()) return;
    const auto& importer = (*it)["Importer"];
    for (const char* key : {"game_folder", "launcher_folder"}) {
        if (!importer.contains(key) || !importer[key].is_string()) continue;
        std::wstring value = Utf8ToWide(importer[key].get<std::string>());
        if (value.empty()) continue;
        std::filesystem::path path(value);
        if (path.is_relative()) path = root / path;
        AddCandidate(modules, path, xxmi_exe, "XXMI config", candidates);
        AddFolderCandidates(modules, module, path, xxmi_exe, "XXMI config",
                            candidates);
    }
}

void CollectKnownCandidates(const std::vector<XXMIModuleDefinition>& modules,
                            std::wstring_view module,
                            const std::filesystem::path& xxmi_exe,
                            std::atomic_bool* cancel,
                            std::vector<XXMIGameCandidate>* candidates) {
    const auto* definition = FindModuleDefinition(modules, module);
    if (!definition) return;
    std::vector<std::wstring> names = definition->game_exe_names;
    names.insert(names.end(), definition->process_exe_names.begin(),
                 definition->process_exe_names.end());
    names.insert(names.end(), definition->launcher_exe_names.begin(),
                 definition->launcher_exe_names.end());
    for (const auto& name : names) {
        if (cancel && cancel->load()) return;
        if (const auto found = FindQuickCandidates(name, xxmi_exe.wstring(), cancel)) {
            AddCandidate(modules, *found, xxmi_exe, "known path", candidates);
        }
    }
}

void CollectRegistryCandidates(const std::vector<XXMIModuleDefinition>& modules,
                               const std::filesystem::path& xxmi_exe,
                               std::vector<XXMIGameCandidate>* candidates) {
    static constexpr const wchar_t* keys[] = {
        L"SOFTWARE\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell\\MuiCache",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FeatureUsage\\AppSwitched",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FeatureUsage\\ShowJumpView",
    };
    for (const auto* key_path : keys) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, key_path, 0, KEY_READ, &key) != ERROR_SUCCESS) {
            continue;
        }
        DWORD value_count = 0;
        DWORD max_name = 0;
        DWORD max_data = 0;
        if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                             &value_count, &max_name, &max_data, nullptr, nullptr) ==
            ERROR_SUCCESS) {
            std::wstring name(max_name + 1, L'\0');
            std::vector<BYTE> data(max_data + 2);
            for (DWORD index = 0; index < value_count; ++index) {
                DWORD name_size = static_cast<DWORD>(name.size());
                DWORD data_size = static_cast<DWORD>(data.size());
                DWORD type = 0;
                if (RegEnumValueW(key, index, name.data(), &name_size, nullptr, &type,
                                  data.data(), &data_size) != ERROR_SUCCESS) {
                    continue;
                }
                std::string text = WideToUtf8(std::wstring_view(name.data(), name_size));
                if (type == REG_SZ || type == REG_EXPAND_SZ) {
                    text += "\n" + WideToUtf8(std::wstring_view(
                        reinterpret_cast<const wchar_t*>(data.data()), data_size / sizeof(wchar_t)));
                }
                for (const auto& path : ExtractExecutablePaths(text)) {
                    AddCandidate(modules, path, xxmi_exe, "registry", candidates);
                }
            }
        }
        RegCloseKey(key);
    }
}

std::filesystem::path CanonicalizedPath(const std::filesystem::path& path) {
    std::error_code ec;
    const auto result = std::filesystem::weakly_canonical(path, ec);
    return ec ? path.lexically_normal() : result;
}
std::filesystem::path ResolveShortcutTarget(const std::filesystem::path& shortcut) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&link)))) {
        return {};
    }
    IPersistFile* file = nullptr;
    std::filesystem::path result;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
        if (SUCCEEDED(file->Load(shortcut.c_str(), STGM_READ))) {
            wchar_t target[MAX_PATH]{};
            WIN32_FIND_DATAW data{};
            if (SUCCEEDED(link->GetPath(target, MAX_PATH, &data, SLGP_RAWPATH))) {
                result = target;
            }
        }
        file->Release();
    }
    link->Release();
    return result;
}

void AddLauncherCandidate(const std::filesystem::path& path,
                          std::string_view source,
                          std::vector<XXMILauncherCandidate>* candidates) {
    if (!FileExists(path) ||
        _wcsicmp(path.filename().c_str(), L"XXMI Launcher.exe") != 0) {
        return;
    }
    const auto key = ToLower(CanonicalizedPath(path).wstring());
    for (const auto& existing : *candidates) {
        if (ToLower(CanonicalizedPath(existing.program).wstring()) == key) return;
    }
    candidates->push_back({CanonicalizedPath(path), std::string(source)});
}

void CollectLauncherRegistry(std::vector<XXMILauncherCandidate>* candidates) {
    static constexpr const wchar_t* keys[] = {
        L"SOFTWARE\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\Shell\\MuiCache",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FeatureUsage\\AppSwitched",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FeatureUsage\\ShowJumpView",
    };
    for (const auto* key_path : keys) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, key_path, 0, KEY_READ, &key) !=
            ERROR_SUCCESS) {
            continue;
        }
        DWORD value_count = 0;
        DWORD max_name = 0;
        DWORD max_data = 0;
        if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr,
                             nullptr, &value_count, &max_name, &max_data,
                             nullptr, nullptr) == ERROR_SUCCESS) {
            std::wstring name(max_name + 1, L'\0');
            std::vector<BYTE> data(max_data + 2);
            for (DWORD index = 0; index < value_count; ++index) {
                DWORD name_size = static_cast<DWORD>(name.size());
                DWORD data_size = static_cast<DWORD>(data.size());
                DWORD type = 0;
                if (RegEnumValueW(key, index, name.data(), &name_size, nullptr,
                                  &type, data.data(), &data_size) !=
                    ERROR_SUCCESS) {
                    continue;
                }
                std::string text =
                    WideToUtf8(std::wstring_view(name.data(), name_size));
                if (type == REG_SZ || type == REG_EXPAND_SZ) {
                    text += "\n" + WideToUtf8(std::wstring_view(
                        reinterpret_cast<const wchar_t*>(data.data()),
                        data_size / sizeof(wchar_t)));
                }
                for (const auto& path : ExtractExecutablePaths(text)) {
                    AddLauncherCandidate(path, "registry", candidates);
                }
            }
        }
        RegCloseKey(key);
    }
}

void CollectLauncherShortcuts(std::vector<XXMILauncherCandidate>* candidates) {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const std::vector<std::filesystem::path> roots = {
        KnownFolder(FOLDERID_Desktop), KnownFolder(FOLDERID_PublicDesktop),
        KnownFolder(FOLDERID_StartMenu), KnownFolder(FOLDERID_Programs),
        KnownFolder(FOLDERID_LocalAppData)};
    for (const auto& root : roots) {
        if (root.empty() || !DirectoryExists(root)) continue;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied,
                 ec);
             !ec && it != std::filesystem::recursive_directory_iterator();
             it.increment(ec)) {
            if (it.depth() > 4) {
                it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            if (_wcsicmp(it->path().filename().c_str(),
                         L"XXMI Launcher.lnk") == 0) {
                AddLauncherCandidate(ResolveShortcutTarget(it->path()),
                                     "shortcut", candidates);
            }
        }
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
}

void CollectLauncherKnownPaths(std::vector<XXMILauncherCandidate>* candidates) {
    const std::vector<std::filesystem::path> roots = {
        KnownFolder(FOLDERID_ProgramFiles),
        KnownFolder(FOLDERID_ProgramFilesX86),
        KnownFolder(FOLDERID_LocalAppData),
        KnownFolder(FOLDERID_RoamingAppData)};
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((drives & (1u << (letter - L'A'))) == 0) continue;
        const std::wstring drive = {letter, L':', L'\\'};
        const UINT type = GetDriveTypeW(drive.c_str());
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        AddLauncherCandidate(std::filesystem::path(drive) / L"XXMI" /
                                 L"Resources" / L"Bin" / L"XXMI Launcher.exe",
                             "known path", candidates);
        AddLauncherCandidate(std::filesystem::path(drive) / L"game" / L"XXMI" /
                                 L"Resources" / L"Bin" / L"XXMI Launcher.exe",
                             "known path", candidates);
        AddLauncherCandidate(std::filesystem::path(drive) / L"Games" / L"XXMI" /
                                 L"Resources" / L"Bin" / L"XXMI Launcher.exe",
                             "known path", candidates);
    }
    for (const auto& root : roots) {
        AddLauncherCandidate(root / L"XXMI" / L"Resources" / L"Bin" /
                                 L"XXMI Launcher.exe",
                             "known path", candidates);
    }
}

void ScanRootsForLauncher(std::atomic_bool* cancel,
                          std::vector<XXMILauncherCandidate>* candidates) {
    std::vector<std::filesystem::path> roots = {
        KnownFolder(FOLDERID_ProgramFiles),
        KnownFolder(FOLDERID_ProgramFilesX86),
        KnownFolder(FOLDERID_LocalAppData),
        KnownFolder(FOLDERID_RoamingAppData)};
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((drives & (1u << (letter - L'A'))) == 0) continue;
        const std::wstring drive = {letter, L':', L'\\'};
        const UINT type = GetDriveTypeW(drive.c_str());
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) {
            roots.emplace_back(drive);
        }
    }
    std::set<std::wstring> scanned;
    for (const auto& root : roots) {
        if (root.empty() || (cancel && cancel->load())) continue;
        if (!scanned.insert(ToLower(root.lexically_normal().wstring())).second) {
            continue;
        }
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied,
                 ec);
             !ec && it != std::filesystem::recursive_directory_iterator();
             it.increment(ec)) {
            if (cancel && cancel->load()) return;
            if (it.depth() > 6) {
                it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            if (_wcsicmp(it->path().filename().c_str(),
                         L"XXMI Launcher.exe") == 0) {
                AddLauncherCandidate(it->path(), "deep scan", candidates);
            }
        }
    }
}

}  // namespace

namespace {

std::vector<std::filesystem::path> ExtractQuotedDirectories(std::string_view text);

std::vector<std::filesystem::path> ExtractGameRoots(
    std::string_view text, const std::vector<XXMIModuleDefinition>& modules,
    std::wstring_view module) {
    std::vector<std::filesystem::path> result;
    const auto* definition = FindModuleDefinition(modules, module);
    if (!definition) return result;
    const std::string lower_text = ToLower(std::string(text));
    std::set<std::wstring> seen;
    for (const auto& directory : definition->required_game_directories) {
        const std::string needle = ToLower(WideToUtf8(directory));
        if (needle.empty()) continue;
        size_t position = lower_text.find(needle);
        while (position != std::string::npos) {
            size_t start = position;
            while (start >= 2) {
                if (std::isalpha(static_cast<unsigned char>(text[start - 2])) &&
                    text[start - 1] == ':') {
                    start -= 2;
                    break;
                }
                if (start == 0) break;
                --start;
            }
            if (start < position &&
                (text[start + 2] == '\\' || text[start + 2] == '/')) {
                const auto path = std::filesystem::path(
                    Utf8ToWide(text.substr(start, position - start))).lexically_normal();
                if (DirectoryExists(path)) {
                    const auto key = ToLower(path.wstring());
                    if (seen.insert(key).second) result.push_back(path);
                }
            }
            position = lower_text.find(needle, position + needle.size());
        }
    }
    return result;
}

void AddTextFileCandidates(const std::vector<XXMIModuleDefinition>& modules,
                           std::wstring_view module,
                           const std::filesystem::path& file,
                           const std::filesystem::path& xxmi_exe,
                           std::string_view source,
                           std::vector<XXMIGameCandidate>* candidates) {
    if (!FileExists(file)) return;
    if (const auto text = ReadUtf8(file)) {
        for (const auto& path : ExtractExecutablePaths(*text)) {
            AddCandidate(modules, path, xxmi_exe, source, candidates);
        }
        for (const auto& path : ExtractQuotedDirectories(*text)) {
            AddFolderCandidates(modules, module, path, xxmi_exe, source, candidates);
        }
        for (const auto& path : ExtractGameRoots(*text, modules, module)) {
            AddFolderCandidates(modules, module, path, xxmi_exe, source, candidates);
        }
    }
}

void CollectLogCandidates(const std::vector<XXMIModuleDefinition>& modules,
                          std::wstring_view module,
                          const std::filesystem::path& xxmi_exe,
                          std::vector<XXMIGameCandidate>* candidates) {
    const auto local = KnownFolder(FOLDERID_LocalAppData);
    const auto local_low = local.parent_path() / L"LocalLow";
    std::vector<std::filesystem::path> files;
    if (module == L"GIMI") {
        files = {local_low / L"miHoYo" / L"Genshin Impact" / L"output_log.txt",
                 local_low / L"miHoYo" / L"Genshin Impact" / L"output_log.txt.last"};
    } else if (module == L"HIMI") {
        files = {local_low / L"miHoYo" / L"Honkai Impact 3rd" / L"output_log.txt"};
    } else if (module == L"SRMI") {
        files = {local_low / L"Cognosphere" / L"Star Rail" / L"Player.log",
                 local_low / L"Cognosphere" / L"Star Rail" / L"Player-prev.log",
                 local_low / L"Cognosphere" / L"Star Rail" / L"output_log.txt"};
    } else if (module == L"ZZMI") {
        files = {local_low / L"miHoYo" / L"ZenlessZoneZero" / L"Player.log",
                 local_low / L"miHoYo" / L"ZenlessZoneZero" / L"Player-prev.log",
                 local_low / L"miHoYo" / L"ZenlessZoneZero" / L"output_log.txt"};
    } else if (module == L"EFMI") {
        files = {local_low / L"Gryphline" / L"Endfield" / L"Player.log"};
    }
    for (const auto& file : files) AddTextFileCandidates(
        modules, module, file, xxmi_exe, "game log", candidates);

    const auto hyp = KnownFolder(FOLDERID_RoamingAppData) / L"Cognosphere" / L"HYP";
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(
             hyp, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (it.depth() > 5) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && _wcsicmp(it->path().filename().c_str(),
                                                 L"gamedata.dat") == 0) {
            AddTextFileCandidates(modules, module, it->path(), xxmi_exe, "HoyoPlay",
                                  candidates);
        }
    }

    const auto kuro = KnownFolder(FOLDERID_RoamingAppData) / L"KRLauncher";
    for (auto it = std::filesystem::recursive_directory_iterator(
             kuro, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (it.depth() > 5) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec) ||
            _wcsicmp(it->path().filename().c_str(), L"kr_starter_game.json") != 0) {
            continue;
        }
        if (const auto document = ReadJson(it->path()); document &&
            document->contains("path") && (*document)["path"].is_string()) {
            const auto path = std::filesystem::path(
                Utf8ToWide((*document)["path"].get<std::string>()));
            AddCandidate(modules, path, xxmi_exe, "Kuro launcher", candidates);
            AddFolderCandidates(modules, module, path, xxmi_exe, "Kuro launcher",
                                candidates);
        }
    }
}

}  // namespace

namespace {

std::vector<std::filesystem::path> ExtractQuotedDirectories(std::string_view text) {
    std::vector<std::filesystem::path> result;
    std::set<std::wstring> seen;
    for (size_t index = 0; index + 2 < text.size(); ++index) {
        if (!std::isalpha(static_cast<unsigned char>(text[index])) ||
            text[index + 1] != ':' ||
            (text[index + 2] != '\\' && text[index + 2] != '/')) {
            continue;
        }
        size_t end = text.find_first_of("\"\r\n", index + 3);
        if (end == std::string_view::npos) end = text.size();
        const auto path = std::filesystem::path(
            Utf8ToWide(text.substr(index, end - index))).lexically_normal();
        if (!DirectoryExists(path)) continue;
        const auto key = ToLower(path.wstring());
        if (seen.insert(key).second) result.push_back(path);
        index = end == 0 ? end : end - 1;
    }
    return result;
}

void CollectSteamCandidates(const std::vector<XXMIModuleDefinition>& modules,
                            std::wstring_view module,
                            const std::filesystem::path& xxmi_exe,
                            std::vector<XXMIGameCandidate>* candidates) {
    std::vector<std::filesystem::path> steam_roots;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ,
                      &key) == ERROR_SUCCESS) {
        for (const wchar_t* value_name : {L"SteamPath", L"SteamExe"}) {
            std::wstring value(32768, L'\0');
            DWORD size = static_cast<DWORD>(value.size() * sizeof(wchar_t));
            DWORD type = 0;
            if (RegQueryValueExW(key, value_name, nullptr, &type,
                                 reinterpret_cast<LPBYTE>(value.data()), &size) ==
                ERROR_SUCCESS) {
                value.resize(size / sizeof(wchar_t));
                auto path = std::filesystem::path(value);
                if (FileExists(path)) path = path.parent_path();
                if (DirectoryExists(path)) steam_roots.push_back(path);
            }
        }
        RegCloseKey(key);
    }
    const auto program_files = KnownFolder(FOLDERID_ProgramFilesX86);
    if (!program_files.empty()) {
        const auto fallback = program_files / L"Steam";
        if (DirectoryExists(fallback)) steam_roots.push_back(fallback);
    }

    std::set<std::wstring> libraries;
    for (const auto& root : steam_roots) {
        libraries.insert(ToLower(root.wstring()));
        for (const auto& manifest : {root / L"steamapps" / L"libraryfolders.vdf",
                                     root / L"config" / L"libraryfolders.vdf"}) {
            if (!FileExists(manifest)) continue;
            if (const auto text = ReadUtf8(manifest)) {
                for (const auto& library : ExtractQuotedDirectories(*text)) {
                    libraries.insert(ToLower(library.wstring()));
                }
            }
        }
    }
    for (const auto& raw : libraries) {
        const std::filesystem::path library(raw);
        const auto common = library / L"steamapps" / L"common";
        if (!DirectoryExists(common)) continue;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(
                 common, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (ec) break;
            if (entry.is_directory(ec)) {
                AddFolderCandidates(modules, module, entry.path(), xxmi_exe, "Steam",
                                    candidates);
            }
        }
    }
}

void CollectEpicCandidates(const std::vector<XXMIModuleDefinition>& modules,
                           std::wstring_view module,
                           const std::filesystem::path& xxmi_exe,
                           std::vector<XXMIGameCandidate>* candidates) {
    const auto data = ReadJson(KnownFolder(FOLDERID_ProgramData) / L"Epic" /
                               L"UnrealEngineLauncher" / L"LauncherInstalled.dat");
    if (!data || !data->contains("InstallationList") ||
        !(*data)["InstallationList"].is_array()) return;
    for (const auto& item : (*data)["InstallationList"]) {
        if (!item.is_object() || !item.contains("InstallLocation") ||
            !item["InstallLocation"].is_string()) continue;
        const auto folder = std::filesystem::path(
            Utf8ToWide(item["InstallLocation"].get<std::string>()));
        AddFolderCandidates(modules, module, folder, xxmi_exe, "Epic", candidates);
    }
}

void CollectPlatformCandidates(const std::vector<XXMIModuleDefinition>& modules,
                               std::wstring_view module,
                               const std::filesystem::path& xxmi_exe,
                               std::vector<XXMIGameCandidate>* candidates) {
    CollectSteamCandidates(modules, module, xxmi_exe, candidates);
    CollectEpicCandidates(modules, module, xxmi_exe, candidates);
}

}  // namespace

std::optional<std::filesystem::path> XXMIScanner::FindGame(
    std::wstring_view exe_name, std::wstring_view xxmi_exe, std::atomic_bool* cancel) {
    return FindQuickCandidates(exe_name, xxmi_exe, cancel);
}

std::optional<std::filesystem::path> XXMIScanner::FindGameDeep(
    std::wstring_view exe_name, std::wstring_view xxmi_exe, std::atomic_bool* cancel) {
    if (auto found = FindGame(exe_name, xxmi_exe, cancel)) return found;

    const std::wstring target_exe(exe_name);
    std::vector<std::filesystem::path> roots = {
        KnownFolder(FOLDERID_ProgramFiles),
        KnownFolder(FOLDERID_ProgramFilesX86),
        KnownFolder(FOLDERID_LocalAppData),
        KnownFolder(FOLDERID_RoamingAppData),
    };
    if (!xxmi_exe.empty()) {
        roots.push_back(XxmiRootFromExe(std::filesystem::path(xxmi_exe)));
    }
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((drives & (1u << (letter - L'A'))) == 0) continue;
        std::wstring drive_text = {letter, L':', L'\\'};
        const UINT type = GetDriveTypeW(drive_text.c_str());
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) {
            roots.emplace_back(drive_text);
        }
    }

    std::set<std::wstring> scanned_roots;
    for (const auto& root : roots) {
        if (root.empty() || (cancel && cancel->load())) continue;
        const std::wstring key = ToLower(root.lexically_normal().wstring());
        if (!scanned_roots.insert(key).second) continue;

        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, ec);
             it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (cancel && cancel->load()) return std::nullopt;
            if (it.depth() > 6) {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_directory(ec) && IsSkippedDirectory(it->path())) {
                it.disable_recursion_pending();
                if (ec) ec.clear();
                continue;
            }
            if (it->is_regular_file(ec) &&
                _wcsicmp(it->path().filename().c_str(), target_exe.c_str()) == 0) {
                return it->path();
            }
            if (ec) ec.clear();
        }
    }
    return std::nullopt;
}

namespace {

std::vector<std::filesystem::path> ScanRootsForModule(
    const std::vector<XXMIModuleDefinition>& modules, std::wstring_view module,
    const std::filesystem::path& xxmi_exe, std::atomic_bool* cancel,
    std::vector<XXMIGameCandidate>* candidates) {
    const auto* definition = FindModuleDefinition(modules, module);
    if (!definition) return {};
    std::vector<std::wstring> names = definition->game_exe_names;
    names.insert(names.end(), definition->process_exe_names.begin(),
                 definition->process_exe_names.end());
    std::set<std::wstring> wanted;
    for (const auto& name : names) wanted.insert(ToLower(name));

    std::vector<std::filesystem::path> roots = {
        KnownFolder(FOLDERID_ProgramFiles),
        KnownFolder(FOLDERID_ProgramFilesX86),
        KnownFolder(FOLDERID_LocalAppData),
        KnownFolder(FOLDERID_RoamingAppData),
    };
    if (!xxmi_exe.empty()) roots.push_back(XxmiRootFromExe(xxmi_exe));
    const DWORD drives = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((drives & (1u << (letter - L'A'))) == 0) continue;
        const std::wstring drive = {letter, L':', L'\\'};
        if (GetDriveTypeW(drive.c_str()) == DRIVE_FIXED ||
            GetDriveTypeW(drive.c_str()) == DRIVE_REMOVABLE) {
            roots.emplace_back(drive);
        }
    }

    std::set<std::wstring> scanned;
    for (const auto& root : roots) {
        if (root.empty() || (cancel && cancel->load())) continue;
        if (!scanned.insert(ToLower(root.lexically_normal().wstring())).second) continue;
        std::error_code ec;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (cancel && cancel->load()) return {};
            if (it.depth() > 6) {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_directory(ec) && IsSkippedDirectory(it->path())) {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_regular_file(ec) && wanted.contains(ToLower(it->path().filename().wstring()))) {
                AddCandidate(modules, it->path(), xxmi_exe, "deep scan", candidates);
            }
            if (ec) ec.clear();
        }
    }
    return {};
}

void FilterModule(std::wstring_view module, std::vector<XXMIGameCandidate>* candidates) {
    const auto wanted = ToLower(module);
    candidates->erase(
        std::remove_if(candidates->begin(), candidates->end(), [&](const auto& value) {
            return ToLower(Utf8ToWide(value.module)) != wanted;
        }),
        candidates->end());
}

}  // namespace

std::vector<XXMIGameCandidate> XXMIScanner::FindGames(
    std::wstring_view module,
    const std::vector<XXMIModuleDefinition>& modules,
    std::wstring_view xxmi_exe, std::atomic_bool* cancel) {
    std::vector<XXMIGameCandidate> candidates;
    const std::filesystem::path exe(xxmi_exe);
    CollectConfigCandidates(modules, module, exe, &candidates);
    CollectRegistryCandidates(modules, exe, &candidates);
    CollectKnownCandidates(modules, module, exe, cancel, &candidates);
    FilterModule(module, &candidates);
    return candidates;
}

std::vector<XXMIGameCandidate> XXMIScanner::FindGamesDeep(
    std::wstring_view module,
    const std::vector<XXMIModuleDefinition>& modules,
    std::wstring_view xxmi_exe, std::atomic_bool* cancel) {
    std::vector<XXMIGameCandidate> candidates = FindGames(module, modules, xxmi_exe, cancel);
    const std::filesystem::path exe(xxmi_exe);
    CollectLogCandidates(modules, module, exe, &candidates);
    CollectPlatformCandidates(modules, module, exe, &candidates);
    FilterModule(module, &candidates);
    if (candidates.empty() && !(cancel && cancel->load())) {
        ScanRootsForModule(modules, module, exe, cancel, &candidates);
        FilterModule(module, &candidates);
    }
    return candidates;
}

std::vector<XXMILauncherCandidate> XXMIScanner::FindLaunchersDeep(
    const std::vector<std::filesystem::path>& seeds,
    std::atomic_bool* cancel) {
    std::vector<XXMILauncherCandidate> candidates;
    for (const auto& seed : seeds) {
        AddLauncherCandidate(seed, "existing config", &candidates);
    }
    CollectLauncherRegistry(&candidates);
    CollectLauncherShortcuts(&candidates);
    CollectLauncherKnownPaths(&candidates);
    if (candidates.empty() && !(cancel && cancel->load())) {
        ScanRootsForLauncher(cancel, &candidates);
    }
    candidates.erase(
        std::remove_if(candidates.begin(), candidates.end(), [](const auto& value) {
            return !XXMIScanner::ValidateLauncher(value.program);
        }),
        candidates.end());
    return candidates;
}

bool XXMIScanner::ValidateLauncher(const std::filesystem::path& program,
                                   std::filesystem::path* root) {
    if (!FileExists(program) ||
        _wcsicmp(program.filename().c_str(), L"XXMI Launcher.exe") != 0) {
        return false;
    }
    auto current = CanonicalizedPath(program.parent_path());
    for (int depth = 0; depth < 6 && !current.empty(); ++depth) {
        if (DirectoryExists(current / L"Resources") ||
            FileExists(current / L"XXMI Launcher Config.json") ||
            DirectoryExists(current / L"GIMI") ||
            DirectoryExists(current / L"ZZMI")) {
            if (root) *root = current;
            return true;
        }
        const auto parent = current.parent_path();
        if (parent == current) break;
        current = parent;
    }
    return false;
}

std::vector<XXMIGameCandidate> XXMIScanner::FindPresetCandidatesDeep(
    const GamePresetDefinition& preset,
    const std::vector<XXMIModuleDefinition>& modules,
    std::wstring_view xxmi_exe, std::atomic_bool* cancel) {
    const auto definition = BuildGamePresetModule(preset, modules);
    auto candidates =
        FindGamesDeep(Utf8ToWide(definition.module), {definition}, xxmi_exe,
                      cancel);
    candidates.erase(
        std::remove_if(candidates.begin(), candidates.end(),
                       [&](const auto& candidate) {
                           const auto name = candidate.target_program.filename().wstring();
                           return std::none_of(
                               preset.candidate_exe_names.begin(),
                               preset.candidate_exe_names.end(),
                               [&](const auto& wanted) {
                                   return _wcsicmp(name.c_str(), wanted.c_str()) == 0;
                               });
                       }),
        candidates.end());
    return candidates;
}

namespace {

std::filesystem::path FullShaderPackPath() {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw))) {
        return {};
    }
    std::filesystem::path result =
        std::filesystem::path(raw) / L"ReShade-Launcher" / L"shader-packs" /
        L"full.zip";
    CoTaskMemFree(raw);
    return result;
}

Json ReadPackManifest(const std::filesystem::path& pack_path) {
    if (!FileExists(pack_path)) return {};
    mz_zip_archive archive{};
    if (!mz_zip_reader_init_file(
            &archive, WideToUtf8(pack_path.wstring()).c_str(), 0)) {
        return {};
    }
    Json manifest;
    const int index =
        mz_zip_reader_locate_file(&archive, "pack.json", nullptr, 0);
    if (index >= 0) {
        size_t size = 0;
        void* data = mz_zip_reader_extract_to_heap(
            &archive, static_cast<mz_uint>(index), &size, 0);
        if (data) {
            try {
                manifest = Json::parse(std::string_view(
                    static_cast<const char*>(data), size));
            } catch (...) {
                manifest = {};
            }
            mz_free(data);
        }
    }
    mz_zip_reader_end(&archive);
    return manifest;
}

bool IsShaderPackManifest(const Json& manifest) {
    return manifest.is_object() && manifest.contains("files") &&
           manifest["files"].is_array();
}

Json ReadShaderManifest(const AppData& app, ShaderPackManager::Mode mode) {
    const wchar_t* sidecar =
        mode == ShaderPackManager::Mode::Lite
            ? L"shader-packs/lite-manifest.json"
            : L"shader-packs/full-manifest.json";
    if (const auto manifest = ReadJson(app.resource_path(sidecar));
        manifest && IsShaderPackManifest(*manifest)) {
        return *manifest;
    }
    const auto pack_path =
        mode == ShaderPackManager::Mode::Lite
            ? app.resource_path(L"shader-packs/lite.zip")
            : FullShaderPackPath();
    return ReadPackManifest(pack_path);
}

void AddManifestHashes(
    const Json& manifest,
    std::unordered_map<std::string, std::string>* hashes) {
    if (!hashes || !manifest.is_object() || !manifest.contains("files") ||
        !manifest["files"].is_array()) {
        return;
    }
    for (const auto& item : manifest["files"]) {
        if (!item.is_object() || !item.contains("path") ||
            !item.contains("sha256") || !item["path"].is_string() ||
            !item["sha256"].is_string()) {
            continue;
        }
        (*hashes)[ToLower(item["path"].get<std::string>())] =
            ToLower(item["sha256"].get<std::string>());
    }
}

void AddManifestPaths(const Json& manifest,
                      std::unordered_set<std::string>* paths) {
    if (!paths || !IsShaderPackManifest(manifest)) return;
    for (const auto& item : manifest["files"]) {
        if (item.is_object() && item.contains("path") &&
            item["path"].is_string()) {
            paths->insert(ToLower(item["path"].get<std::string>()));
        }
    }
}

bool RemoveKnownManagedShaderExtras(const AppData& app,
                                    ShaderPackManager::Mode mode,
                                    std::string* error) {
    const auto active = app.reshade_dir() / L"reshade_shaders";
    if (!DirectoryExists(active)) return true;

    const auto target_manifest = ReadShaderManifest(app, mode);
    if (!IsShaderPackManifest(target_manifest)) {
        if (error) *error = "Cannot read the active shader pack manifest";
        return false;
    }

    std::unordered_set<std::string> target_paths;
    AddManifestPaths(target_manifest, &target_paths);

    std::unordered_map<std::string, std::string> managed_hashes;
    AddManifestHashes(
        ReadJson(app.custom_data_dir() / L"shader_pack_manifest.json")
            .value_or(Json::object()),
        &managed_hashes);
    AddManifestHashes(ReadShaderManifest(app, ShaderPackManager::Mode::Lite),
                      &managed_hashes);
    AddManifestHashes(ReadShaderManifest(app, ShaderPackManager::Mode::Full),
                      &managed_hashes);

    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(
             active, std::filesystem::directory_options::skip_permission_denied,
             ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto relative = Utf8GenericRelative(it->path(), active, ec);
        if (ec) break;
        const auto key = ToLower(relative);
        if (target_paths.contains(key)) continue;
        const auto hash_it = managed_hashes.find(key);
        if (hash_it == managed_hashes.end()) continue;
        if (ToLower(Sha256File(it->path())) != hash_it->second) continue;
        std::filesystem::remove(it->path(), ec);
        if (ec) break;
    }
    if (ec) {
        if (error) *error = "Cannot remove stale managed shader files";
        return false;
    }
    return true;
}

bool MirrorDirectoryContents(const std::filesystem::path& source,
                             const std::filesystem::path& destination,
                             std::string* error) {
    if (!DirectoryExists(source)) {
        if (error) *error = "Shader source directory is missing";
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(destination, ec);
    if (ec) {
        if (error) {
            *error = "Cannot create shader destination directory: " +
                     WideToUtf8(destination.wstring()) + " (" +
                     ec.message() + ")";
        }
        return false;
    }

    std::unordered_set<std::string> source_files;
    std::filesystem::path failed_source;
    std::filesystem::path failed_target;
    std::string failed_relative;
    for (auto it = std::filesystem::recursive_directory_iterator(
             source, std::filesystem::directory_options::skip_permission_denied,
             ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const auto relative = Utf8GenericRelative(it->path(), source, ec);
        if (ec || relative.empty()) break;
        failed_source = it->path();
        failed_relative = relative;
        const auto target =
            destination / std::filesystem::path(Utf8ToWide(relative));
        failed_target = target;
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) break;
        std::filesystem::copy_file(
            it->path(), target,
            std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) break;
        source_files.insert(ToLower(relative));
    }
    if (ec) {
        if (error) {
            *error = "Cannot copy shader directory contents: " +
                     WideToUtf8(failed_source.wstring()) + " -> " +
                     WideToUtf8(failed_target.wstring()) +
                     (failed_relative.empty()
                          ? ""
                          : " [" + failed_relative + "]") +
                     " (" + ec.message() + ")";
        }
        return false;
    }

    std::vector<std::filesystem::path> extra_files;
    std::vector<std::filesystem::path> directories;
    for (auto it = std::filesystem::recursive_directory_iterator(
             destination,
             std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (it->is_directory(ec)) {
            directories.push_back(it->path());
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        const auto relative =
            Utf8GenericRelative(it->path(), destination, ec);
        if (ec || relative.empty()) break;
        if (!source_files.contains(ToLower(relative))) {
            extra_files.push_back(it->path());
        }
    }
    if (ec) {
        if (error) {
            *error = "Cannot inspect shader destination directory: " +
                     WideToUtf8(destination.wstring()) + " (" +
                     ec.message() + ")";
        }
        return false;
    }
    for (const auto& path : extra_files) {
        std::filesystem::remove(path, ec);
        if (ec) {
            if (error) {
                *error = "Cannot remove stale shader file: " +
                         WideToUtf8(path.wstring()) + " (" +
                         ec.message() + ")";
            }
            return false;
        }
    }

    std::sort(directories.begin(), directories.end(),
              [](const auto& left, const auto& right) {
                  return left.native().size() > right.native().size();
              });
    for (const auto& directory : directories) {
        std::error_code remove_ec;
        if (std::filesystem::is_empty(directory, remove_ec) && !remove_ec) {
            std::filesystem::remove(directory, remove_ec);
        }
    }
    return true;
}

void RestoreOptionalText(const std::filesystem::path& path,
                         const std::optional<std::string>& contents) {
    if (contents) {
        WriteUtf8Atomic(path, *contents);
    } else {
        DeleteFileW(path.c_str());
    }
}

}  // namespace

ShaderPackManager::ShaderPackManager(const AppData& app) : app_(app) {}

ShaderPackManager::Mode ShaderPackManager::CurrentMode() const {
    const auto state = ReadJson(app_.custom_data_dir() / L"shader_pack_state.json");
    if (!state) return Mode::Unknown;
    const auto mode = ToLower(state->value("mode", ""));
    if (mode == "lite") return Mode::Lite;
    if (mode == "full") return Mode::Full;
    return Mode::Unknown;
}

bool ShaderPackManager::Recover() {
    const auto state_path = app_.custom_data_dir() / L"shader_pack_state.json";
    const auto state = ReadJson(state_path);
    if (!state) {
        const auto active = app_.reshade_dir() / L"reshade_shaders";
        size_t file_count = 0;
        std::error_code count_ec;
        if (DirectoryExists(active)) {
            for (auto it = std::filesystem::recursive_directory_iterator(
                     active, std::filesystem::directory_options::skip_permission_denied,
                     count_ec);
                 !count_ec && it != std::filesystem::recursive_directory_iterator();
                 it.increment(count_ec)) {
                if (it->is_regular_file(count_ec)) ++file_count;
            }
        }
        const char* mode = file_count > 200 ? "full" : "lite";
        Json initial = {
            {"mode", mode},
            {"pack_id", file_count > 200 ? "legacy-full" : "lite"},
            {"transaction", false},
            {"legacy_migration", file_count > 0},
        };
        if (file_count == 0) {
            // Keep an empty runtime shader tree empty until the user selects a pack.
            return true;
        }
        if (file_count <= 200) {
            std::string error;
            if (!SetMode(Mode::Lite, true, &error)) {
                state_error_ = error;
                return false;
            }
            return true;
        }
        return WriteJsonAtomic(state_path, initial);
    }
    if (!state->value("transaction", false)) {
        if (const auto mode = CurrentMode(); mode != Mode::Unknown) {
            std::string error;
            if (!RemoveKnownManagedShaderExtras(app_, mode, &error)) {
                state_error_ = error;
                return false;
            }
        }
        return true;
    }
    const auto active = app_.reshade_dir() / L"reshade_shaders";
    const auto backup = app_.reshade_dir() / L"reshade_shaders.rollback";
    const auto staging = app_.reshade_dir() / L"reshade_shaders.stage";
    std::error_code ec;
    if (DirectoryExists(backup)) {
        std::string mirror_error;
        if (!MirrorDirectoryContents(backup, active, &mirror_error)) {
            state_error_ = mirror_error;
            return false;
        }
        std::filesystem::remove_all(backup, ec);
    } else if (!DirectoryExists(active) && DirectoryExists(staging)) {
        std::string mirror_error;
        if (!MirrorDirectoryContents(staging, active, &mirror_error)) {
            state_error_ = mirror_error;
            return false;
        }
    }
    Json recovered = *state;
    recovered["transaction"] = false;
    recovered["backup_active"] = false;
    WriteJsonAtomic(state_path, recovered);
    std::filesystem::remove_all(staging, ec);
    return DirectoryExists(active);
}

bool ShaderPackManager::SetMode(Mode mode, bool keep_custom, std::string* error,
                                std::function<void(int)> progress) {
    if (mode == Mode::Unknown) {
        if (error) *error = "Unknown shader mode";
        return false;
    }
    const auto reshade = app_.reshade_dir();
    const auto active = reshade / L"reshade_shaders";
    const auto staging = reshade / L"reshade_shaders.stage";
    const auto rollback = reshade / L"reshade_shaders.rollback";
    const auto presets_root = reshade / L"Presets";
    std::error_code ec;
    std::filesystem::remove_all(staging, ec);
    std::filesystem::create_directories(staging, ec);

    Json pack_manifest;
    if (mode == Mode::Lite) {
        ShaderDependencyFiles dependencies;
        std::string dependency_error;
        if (!ResolvePresetShaderDependencies(presets_root, active, &dependencies,
                                             &dependency_error)) {
            std::filesystem::remove_all(staging, ec);
            if (error) *error = dependency_error;
            return false;
        }
        const auto total = dependencies.shader_files.size() +
                           dependencies.texture_files.size();
        size_t copied = 0;
        auto copy_dependency = [&](const std::filesystem::path& source,
                                   const std::filesystem::path& source_root,
                                   const std::filesystem::path& target_root) {
            std::error_code copy_error;
            const auto relative = Utf8GenericRelative(source, source_root, copy_error);
            if (copy_error || relative.empty()) {
                if (error) {
                    *error = "Cannot resolve shader dependency path: " +
                             WideToUtf8(source.wstring());
                }
                return false;
            }
            const auto target = staging / target_root / Utf8ToWide(relative);
            std::filesystem::create_directories(target.parent_path(), copy_error);
            if (copy_error) {
                if (error) *error = "Cannot create shader dependency directory: " +
                                     WideToUtf8(target.parent_path().wstring());
                return false;
            }
            std::filesystem::copy_file(source, target,
                                       std::filesystem::copy_options::overwrite_existing,
                                       copy_error);
            if (copy_error) {
                if (error) {
                    *error = "Cannot copy shader dependency: " +
                             WideToUtf8(source.wstring()) + " (" +
                             copy_error.message() + ")";
                }
                return false;
            }
            ++copied;
            if (progress && total) progress(static_cast<int>(copied * 80 / total));
            return true;
        };
        for (const auto& source : dependencies.shader_files) {
            if (!copy_dependency(source, active / L"Shaders", L"Shaders")) return false;
        }
        for (const auto& source : dependencies.texture_files) {
            if (!copy_dependency(source, active / L"Textures", L"Textures")) return false;
        }
        std::string manifest_error;
        if (!BuildShaderPackManifestFromDirectory(staging, "lite", &pack_manifest,
                                                  &manifest_error)) {
            std::filesystem::remove_all(staging, ec);
            if (error) *error = manifest_error;
            return false;
        }
    } else {
            const auto pack_path = FullShaderPackPath();
            if (!FileExists(pack_path)) {
                std::filesystem::remove_all(staging, ec);
                if (error) *error = "Full shader pack is not downloaded";
                return false;
            }

            mz_zip_archive archive{};
        if (!mz_zip_reader_init_file(&archive, WideToUtf8(pack_path.wstring()).c_str(), 0)) {
            if (error) *error = "Cannot open shader pack";
            return false;
        }
        const int manifest_index = mz_zip_reader_locate_file(&archive, "pack.json", nullptr, 0);
        if (manifest_index >= 0) {
            size_t manifest_size = 0;
            void* manifest_data =
                mz_zip_reader_extract_to_heap(&archive, static_cast<mz_uint>(manifest_index),
                                              &manifest_size, 0);
            if (manifest_data) {
                try {
                    pack_manifest = Json::parse(std::string_view(
                        static_cast<const char*>(manifest_data), manifest_size));
                } catch (...) {
                    pack_manifest = Json::object();
                }
                mz_free(manifest_data);
            }
        }
        if (!pack_manifest.is_object() || !pack_manifest.contains("files")) {
            mz_zip_reader_end(&archive);
            if (error) *error = "Shader pack manifest is missing";
            return false;
        }
        const mz_uint count = mz_zip_reader_get_num_files(&archive);
        bool ok = true;
        for (mz_uint index = 0; index < count; ++index) {
            mz_zip_archive_file_stat stat{};
            if (!mz_zip_reader_file_stat(&archive, index, &stat) || stat.m_is_directory) continue;
            const std::string name = stat.m_filename;
            if (name == "pack.json") continue;
            if (name.empty() || name[0] == '/' || name.find('\\') != std::string::npos ||
                name.find("..") != std::string::npos) {
                ok = false;
                break;
            }
            const auto target = staging / Utf8ToWide(name);
            std::filesystem::create_directories(target.parent_path(), ec);
            size_t size = 0;
            void* data = mz_zip_reader_extract_to_heap(&archive, index, &size, 0);
            if (!data) {
                ok = false;
                break;
            }
            std::ofstream output(target, std::ios::binary | std::ios::trunc);
            output.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
            mz_free(data);
            if (!output) {
                ok = false;
                break;
            }
            if (progress && count) {
                progress(static_cast<int>((index + 1) * 80 / count));
            }
        }
        mz_zip_reader_end(&archive);
        if (!ok) {
            std::filesystem::remove_all(staging, ec);
            if (error) *error = "Shader pack extraction failed";
            return false;
        }
        }

    if (keep_custom && DirectoryExists(active)) {
        std::unordered_map<std::string, std::string> managed_hashes;
        if (const auto current =
                ReadJson(app_.custom_data_dir() / L"shader_pack_manifest.json")) {
            AddManifestHashes(*current, &managed_hashes);
        }
        AddManifestHashes(ReadShaderManifest(app_, Mode::Lite),
                          &managed_hashes);
        AddManifestHashes(ReadShaderManifest(app_, Mode::Full),
                          &managed_hashes);
        AddManifestHashes(pack_manifest, &managed_hashes);
        ec.clear();
        for (auto it = std::filesystem::recursive_directory_iterator(
                 active, std::filesystem::directory_options::skip_permission_denied, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            const auto relative =
                Utf8GenericRelative(it->path(), active, ec);
            if (ec || relative.empty()) continue;
            const auto active_hash = ToLower(Sha256File(it->path()));
            const auto hash_it = managed_hashes.find(ToLower(relative));
            const bool unmodified_managed =
                hash_it != managed_hashes.end() &&
                active_hash == hash_it->second;
            if (unmodified_managed) continue;
            const auto destination = staging / Utf8ToWide(relative);
            std::filesystem::create_directories(destination.parent_path(), ec);
            std::filesystem::copy_file(it->path(), destination,
                                       std::filesystem::copy_options::overwrite_existing,
                                       ec);
        }
        if (ec) {
            std::filesystem::remove_all(staging, ec);
            if (error) *error = "Cannot preserve custom shader files";
            return false;
        }
    }
    const auto state_path = app_.custom_data_dir() / L"shader_pack_state.json";
    const auto manifest_path =
        app_.custom_data_dir() / L"shader_pack_manifest.json";
    const auto previous_state = ReadUtf8(state_path);
    const auto previous_manifest = ReadUtf8(manifest_path);
    const bool had_active = DirectoryExists(active);
    Json transaction_state = ReadJson(state_path).value_or(Json::object());
    transaction_state["transaction"] = true;
    transaction_state["backup_active"] = had_active;
    if (!WriteJsonAtomic(state_path, transaction_state)) {
        std::filesystem::remove_all(staging, ec);
        if (error) *error = "Cannot write shader transaction state";
        return false;
    }

    std::filesystem::remove_all(rollback, ec);
    if (had_active) {
        std::string backup_error;
        if (!MirrorDirectoryContents(active, rollback, &backup_error)) {
            std::filesystem::remove_all(rollback, ec);
            std::filesystem::remove_all(staging, ec);
            RestoreOptionalText(state_path, previous_state);
            if (error) {
                *error = backup_error.empty()
                             ? "Cannot back up current shader directory"
                             : backup_error;
            }
            return false;
        }
    }
    std::string activation_error;
    if (!MirrorDirectoryContents(staging, active, &activation_error)) {
        std::error_code rollback_error;
        bool restored = true;
        if (had_active && DirectoryExists(rollback)) {
            std::string restore_error;
            if (!MirrorDirectoryContents(rollback, active, &restore_error)) {
                restored = false;
                rollback_error = std::make_error_code(
                    std::errc::io_error);
            }
        } else {
            std::filesystem::remove_all(active, rollback_error);
            if (rollback_error) restored = false;
        }
        if (restored) {
            std::filesystem::remove_all(rollback, rollback_error);
            std::filesystem::remove_all(staging, rollback_error);
        }
        RestoreOptionalText(state_path, previous_state);
        if (error) {
            *error = rollback_error
                         ? "Cannot activate or restore shader pack"
                         : (activation_error.empty()
                                ? "Cannot activate shader pack"
                                : activation_error);
        }
        return false;
    }

    Json state = {
        {"mode", mode == Mode::Lite ? "lite" : "full"},
        {"pack_id", pack_manifest.value("pack_id", mode == Mode::Lite ? "lite" : "full")},
        {"installed_at", WideToUtf8([] {
             SYSTEMTIME time{};
             GetSystemTime(&time);
             wchar_t buffer[64]{};
             swprintf_s(buffer, L"%04u-%02u-%02uT%02u:%02u:%02uZ", time.wYear,
                        time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond);
             return std::wstring(buffer);
         }())},
        {"transaction", false},
    };
    auto rollback_activation = [&]() {
        std::error_code rollback_error;
        bool restored = true;
        if (had_active && DirectoryExists(rollback)) {
            std::string restore_error;
            if (!MirrorDirectoryContents(rollback, active, &restore_error)) {
                restored = false;
                rollback_error = std::make_error_code(
                    std::errc::io_error);
            }
        } else {
            std::filesystem::remove_all(active, rollback_error);
            if (rollback_error) restored = false;
        }
        if (restored) {
            std::filesystem::remove_all(rollback, rollback_error);
            std::filesystem::remove_all(staging, rollback_error);
        }
        RestoreOptionalText(manifest_path, previous_manifest);
        RestoreOptionalText(state_path, previous_state);
        return !rollback_error;
    };
    if (!WriteJsonAtomic(manifest_path, pack_manifest)) {
        if (!rollback_activation()) {
            if (error) *error = "Cannot write shader manifest or roll back";
        } else if (error) {
            *error = "Cannot write shader manifest";
        }
        return false;
    }
    if (!WriteJsonAtomic(state_path, state)) {
        if (!rollback_activation()) {
            if (error) *error = "Cannot write shader state or roll back";
        } else if (error) {
            *error = "Cannot write shader state";
        }
        return false;
    }
    std::filesystem::remove_all(rollback, ec);
    std::filesystem::remove_all(staging, ec);
    if (progress) progress(100);
    return true;
}

bool OpenInExplorer(const std::filesystem::path& path) {
    if (!DirectoryExists(path)) {
        std::error_code ec;
        std::filesystem::create_directories(path, ec);
    }
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path.c_str(),
                                                  nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

}  // namespace rs
