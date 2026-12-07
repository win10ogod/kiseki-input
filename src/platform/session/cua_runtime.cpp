#include "platform/session/cua_runtime.hpp"
#include "platform/session/cua_process.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <pwd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace kiseki::platform::session {
namespace {
using nlohmann::json;
using detail::path_text;
using detail::run_process;

std::string environment(const char* name) {
    return detail::environment_text(name);
}

#ifndef _WIN32
std::string home_directory() {
    if (const auto home = environment("HOME"); !home.empty() && home.front() == '/') {
        return home;
    }
    struct passwd pwd {};
    struct passwd* result = nullptr;
    long buf_size = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (buf_size <= 0 || buf_size > 16384) buf_size = 4096;
    std::string buffer(static_cast<std::size_t>(buf_size), '\0');
    if (getpwuid_r(getuid(), &pwd, buffer.data(), buffer.size(), &result) == 0 &&
        result != nullptr && result->pw_dir != nullptr && result->pw_dir[0] == '/') {
        return result->pw_dir;
    }
    return {};
}
#endif

std::filesystem::path state_directory() {
    if (const auto path = environment("KISEKI_CUA_STATE_DIR"); !path.empty()) return std::filesystem::u8path(path);
#ifdef _WIN32
    const auto local = environment("LOCALAPPDATA");
    if (local.empty()) throw std::runtime_error("LOCALAPPDATA is not set; set KISEKI_CUA_STATE_DIR explicitly");
    return std::filesystem::u8path(local) / "Kiseki" / "cua";
#elif defined(__APPLE__)
    const auto home = home_directory();
    if (home.empty()) throw std::runtime_error("HOME is not set; set KISEKI_CUA_STATE_DIR explicitly");
    return std::filesystem::u8path(home) / "Library" / "Application Support" / "Kiseki" / "cua";
#else
    const auto xdg = environment("XDG_STATE_HOME");
    if (!xdg.empty() && xdg.front() == '/') {
        return std::filesystem::u8path(xdg) / "kiseki" / "cua";
    }
    const auto home = home_directory();
    if (home.empty()) throw std::runtime_error("HOME is not set; set KISEKI_CUA_STATE_DIR explicitly");
    return std::filesystem::u8path(home) / ".local" / "state" / "kiseki" / "cua";
#endif
}

void ensure_private_directory(const std::filesystem::path& directory) {
    std::error_code ec;
    const bool existed = std::filesystem::exists(directory, ec);
    ec.clear();
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        throw std::runtime_error("cannot create CUA state directory: " + ec.message());
    }
#ifndef _WIN32
    if (!existed) {
        std::filesystem::permissions(
            directory,
            std::filesystem::perms::owner_all,
            std::filesystem::perm_options::replace,
            ec);
    }
    struct stat st {};
    if (lstat(directory.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        throw std::runtime_error("CUA state path is not a directory");
    }
    if (st.st_uid != geteuid()) {
        throw std::runtime_error("CUA state directory is not owned by the current user");
    }
#endif
}

// Kernel-owned lock is released if a setup process crashes. Concurrent workflow
// starts cannot run two installers or start two daemons.
struct SetupLock {
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int handle = -1;
#endif
    SetupLock(const SetupLock&) = delete;
    SetupLock& operator=(const SetupLock&) = delete;
    SetupLock(SetupLock&&) = delete;
    SetupLock& operator=(SetupLock&&) = delete;

    explicit SetupLock(const std::filesystem::path& path) {
        ensure_private_directory(path.parent_path());
#ifdef _WIN32
        handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        OVERLAPPED overlapped{};
        if (handle == INVALID_HANDLE_VALUE || !LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &overlapped)) {
            if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
            throw std::runtime_error("cannot acquire CUA setup lock");
        }
#else
        handle = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (handle < 0) {
            throw std::runtime_error("cannot open CUA setup lock");
        }
        while (flock(handle, LOCK_EX) != 0) {
            if (errno == EINTR) continue;
            close(handle);
            handle = -1;
            throw std::runtime_error("cannot acquire CUA setup lock");
        }
#endif
    }
    ~SetupLock() {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
#else
        if (handle >= 0) close(handle);
#endif
    }
};

OperationResult result(const detail::ProcessResult& process) {
    return {.ok = process.code == 0, .code = process.code,
        .message = process.code == 0 ? process.output : "",
        .error = process.code == 0 ? process.error : process.error + process.output};
}

detail::ProcessResult driver(const std::filesystem::path& binary, std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), path_text(binary));
    return run_process(arguments);
}

std::vector<std::string> daemon_arguments(const std::string& command) {
    std::vector<std::string> arguments{command};
    if (const auto socket = environment("KISEKI_CUA_SOCKET"); !socket.empty()) {
        arguments.insert(arguments.end(), {"--socket", socket});
    }
    return arguments;
}

#ifdef _WIN32
std::string system_powershell_path() {
    wchar_t system_dir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(system_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        throw std::runtime_error("cannot resolve Windows System32 directory for PowerShell");
    }
    const auto full = std::filesystem::path(std::wstring(system_dir, len)) /
                      L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    return path_text(full);
}
#endif

detail::ProcessResult install_driver() {
#ifdef _WIN32
    // Fixed script only: resolve System32 PowerShell explicitly to avoid CWD hijacking,
    // enforce TLS 1.2+ and HTTPS-only destination before executing the downloaded installer.
    const std::string powershell = system_powershell_path();
    const std::string script =
        "$ErrorActionPreference='Stop'; "
        "[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12; "
        "$p=Join-Path ([IO.Path]::GetTempPath()) ('kiseki-cua-install-' + [Guid]::NewGuid().ToString() + '.ps1'); "
        "try { "
        "  $r=Invoke-WebRequest -UseBasicParsing -Uri 'https://cua.ai/driver/install.ps1'; "
        "  if ($r.BaseResponse -and $r.BaseResponse.ResponseUri -and $r.BaseResponse.ResponseUri.Scheme -ne 'https') { throw 'CUA installer redirect left HTTPS' } "
        "  if ([string]::IsNullOrWhiteSpace($r.Content)) { throw 'Downloaded CUA installer script is empty' } "
        "  [IO.File]::WriteAllText($p, $r.Content, [Text.UTF8Encoding]::new($false)); "
        "  & '" + powershell + "' -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $p -NoAutoStart; "
        "  if ($LASTEXITCODE) { exit $LASTEXITCODE } "
        "} finally { Remove-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue }";
    return run_process({powershell, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", script});
#else
    // Download over HTTPS-only redirects into a private 0700 temp file before executing
    // (never pipe an incomplete network stream directly into bash, and avoid CWD PATH lookup).
    return run_process({"/bin/bash", "-euo", "pipefail", "-c",
        "PATH='/usr/local/bin:/usr/bin:/bin'; "
        "tmp=\"$(mktemp -d)\"; trap 'rm -rf \"$tmp\"' EXIT; chmod 700 \"$tmp\"; "
        "curl --proto '=https' --proto-redir '=https' --tlsv1.2 -fsSL 'https://cua.ai/driver/install.sh' -o \"$tmp/install.sh\"; "
        "test -s \"$tmp/install.sh\"; "
        "/bin/bash \"$tmp/install.sh\""});
#endif
}

bool automatic_updates_enabled() {
    const auto preference = environment("KISEKI_CUA_AUTO_UPDATE");
    return preference != "0" && preference != "false" && preference != "off";
}

std::string automatic_update_exception() {
    if (!environment("KISEKI_CUA_DRIVER").empty()) return "explicit KISEKI_CUA_DRIVER is not automatically replaced";
    if (!environment("CUA_DRIVER_RS_VERSION").empty() || !environment("CUA_DRIVER_VERSION").empty()) return "explicit CUA version pin is preserved";
    if (!environment("KISEKI_CUA_SOCKET").empty()) return "custom daemon endpoint is managed by its owner";
    return {};
}

json read_state(const std::filesystem::path& path) {
    std::ifstream stream(path);
    if (!stream) return json::object();
    auto value = json::parse(stream, nullptr, false);
    return value.is_object() ? value : json::object();
}

std::string string_field(const json& object, const char* key) {
    return object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : "";
}

unsigned long long daemon_pid(const std::string& status) {
    const auto parsed = json::parse(status, nullptr, false);
    if (parsed.is_object() && parsed.contains("pid") && parsed["pid"].is_number_unsigned()) {
        return parsed["pid"].get<unsigned long long>();
    }
    std::size_t search_from = 0;
    while (search_from < status.size()) {
        const auto position = status.find("pid:", search_from);
        if (position == std::string::npos) return 0;
        const bool boundary_ok = (position == 0) ||
            (!std::isalnum(static_cast<unsigned char>(status[position - 1])) && status[position - 1] != '_');
        if (boundary_ok) {
            std::size_t digits = position + 4;
            while (digits < status.size() && std::isspace(static_cast<unsigned char>(status[digits]))) ++digits;
            if (digits < status.size() && std::isdigit(static_cast<unsigned char>(status[digits]))) {
                try { return std::stoull(status.substr(digits)); } catch (...) { return 0; }
            }
        }
        search_from = position + 4;
    }
    return 0;
}

json check_update(const std::filesystem::path& binary, bool force) {
    std::vector<std::string> args{"check-update", "--json"};
    if (force) args.push_back("--no-cache");
    const auto checked = driver(binary, args);
    auto payload = json::parse(checked.output, nullptr, false);
    if (checked.code != 0 || !payload.is_object()) {
        throw std::runtime_error("CUA update check failed: " + checked.error + checked.output);
    }
    if (payload.contains("error") && !payload["error"].is_null() && payload["error"] != "") {
        throw std::runtime_error("CUA update check failed: " + payload["error"].dump());
    }
    return payload;
}

void write_state(const std::filesystem::path& path, const json& value) {
    std::error_code ec;
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(path, ec))) {
        throw std::runtime_error("refusing to overwrite symlink CUA state file");
    }
    const std::string serialized = value.dump(2) + "\n";
#ifdef _WIN32
    const auto temporary = path.parent_path() / (path.filename().string() + ".tmp");
    HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot create CUA state temp file");
    DWORD written = 0;
    const bool write_ok = WriteFile(handle, serialized.data(), static_cast<DWORD>(serialized.size()), &written, nullptr) != FALSE &&
                          written == serialized.size() && FlushFileBuffers(handle) != FALSE;
    CloseHandle(handle);
    if (!write_ok) {
        std::filesystem::remove(temporary, ec);
        throw std::runtime_error("cannot save CUA daemon state");
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(temporary, ec);
        throw std::runtime_error("cannot replace CUA daemon state");
    }
#else
    auto tmpl = (path.parent_path() / (path.filename().string() + ".XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const int fd = mkstemp(buf.data());
    if (fd < 0) throw std::runtime_error("cannot create CUA state temp file");
    const std::filesystem::path temporary{buf.data()};
    fchmod(fd, 0600);
    std::size_t written_total = 0;
    bool write_ok = true;
    while (written_total < serialized.size()) {
        const ssize_t n = write(fd, serialized.data() + written_total, serialized.size() - written_total);
        if (n < 0) {
            if (errno == EINTR) continue;
            write_ok = false;
            break;
        }
        written_total += static_cast<std::size_t>(n);
    }
    if (write_ok && fsync(fd) != 0) write_ok = false;
    if (close(fd) != 0) write_ok = false;
    if (!write_ok || rename(temporary.c_str(), path.c_str()) != 0) {
        std::filesystem::remove(temporary, ec);
        throw std::runtime_error("cannot save CUA daemon state");
    }
#endif
}

OperationResult failure(const std::exception& error) {
    return {.ok = false, .code = 2, .message = "", .error = error.what()};
}
}

OperationResult cua_driver_command(const std::vector<std::string>& arguments) {
    const auto binary = cua_driver_path();
    if (binary.empty()) return {.ok = false, .code = 2, .message = "", .error = "cua-driver was not found; run kiseki background cua setup"};
    return result(driver(binary, arguments));
}

OperationResult cua_update(bool apply, bool force_check) {
    try {
        const auto directory = state_directory();
        SetupLock lock(directory / "setup.lock");
        const auto binary = cua_driver_path();
        if (binary.empty()) throw std::runtime_error("cua-driver was not found; run kiseki background cua setup");
        auto state = check_update(binary, force_check);
        if (apply && state.value("update_available", false)) {
            const auto updated = driver(binary, {"update", "--apply"});
            state["apply_output"] = updated.output;
            state["apply_error"] = updated.error;
            state["applied"] = updated.code == 0;
            if (updated.code != 0) return result(updated);
            state["restart_required"] = true;
            state["next_step"] = "Run background cua setup before starting a fresh observation/action workflow";
        } else state["applied"] = false;
        return {.ok = true, .code = 0, .message = state.dump(2), .error = ""};
    } catch (const std::exception& error) { return failure(error); }
}

OperationResult cua_setup(bool update, int startup_wait_ms) {
    try {
        if (startup_wait_ms < 0) throw std::runtime_error("startup wait must be non-negative");
        const auto directory = state_directory();
        SetupLock lock(directory / "setup.lock");
        json report{{"installed", false}, {"updated", false}, {"warnings", json::array()}};
        auto binary = cua_driver_path();
        if (binary.empty()) {
            if (!environment("KISEKI_CUA_DRIVER").empty()) throw std::runtime_error("KISEKI_CUA_DRIVER does not point to an executable; exact overrides never fall back or install a different driver");
            const auto installed = install_driver();
            if (installed.code != 0) return result(installed);
            report["install_output"] = installed.output;
            report["install_diagnostics"] = installed.error;
            binary = cua_driver_path();
            if (binary.empty()) throw std::runtime_error("CUA installer completed but cua-driver was not found; inspect its installation output and set KISEKI_CUA_DRIVER for a custom location");
            report["installed"] = true;
        }

        const auto before = driver(binary, {"--version"});
        if (before.code != 0) return result(before);
        report["binary"] = path_text(binary);
        report["version"] = before.output;
        const auto exception = automatic_update_exception();
        if (update && automatic_updates_enabled() && exception.empty()) {
            // Each workflow start checks the selected channel. An offline check
            // stays visible while leaving the installed runtime usable.
            try {
                auto checked = check_update(binary, true);
                report["update"] = checked;
                if (checked.value("update_available", false)) {
                    const auto applied = driver(binary, {"update", "--apply"});
                    if (applied.code != 0) throw std::runtime_error("CUA update failed: " + applied.error + applied.output);
                    report["updated"] = true;
                    report["update_output"] = applied.output;
                    binary = cua_driver_path();
                    if (binary.empty()) throw std::runtime_error("updated CUA binary was not found");
                    const auto version = driver(binary, {"--version"});
                    if (version.code != 0) throw std::runtime_error("updated CUA version check failed: " + version.error + version.output);
                    report["version"] = version.output;
                }
            } catch (const std::exception& error) { report["warnings"].push_back(error.what()); }
        } else report["update"] = {{"skipped", exception.empty() ? "automatic updates disabled for this workflow" : exception}};

        const bool custom_socket = !environment("KISEKI_CUA_SOCKET").empty();
        auto status = driver(binary, daemon_arguments("status"));
        const auto saved = read_state(directory / "daemon.json");
        const auto pid = daemon_pid(status.output);
        const bool owned = !custom_socket && pid != 0 && saved.contains("pid") && saved["pid"] == pid && string_field(saved, "binary") == path_text(binary);
        const bool changed = owned && string_field(saved, "version") != report.value("version", "");
        if (status.code == 0 && changed) {
            const auto stopped = driver(binary, daemon_arguments("stop"));
            if (stopped.code != 0) return result(stopped);
            status.code = 1;
        }
        if (status.code != 0) {
            if (custom_socket) throw std::runtime_error("configured CUA daemon endpoint is unavailable: " + status.error + status.output);
            auto args = daemon_arguments("serve");
            detail::ProcessResult started;
            bool launched_via_app = false;
#ifdef __APPLE__
            std::error_code resolve_error;
            const auto resolved = std::filesystem::canonical(binary, resolve_error);
            if (!resolve_error && resolved.parent_path().filename() == "MacOS" &&
                resolved.parent_path().parent_path().filename() == "Contents" &&
                resolved.parent_path().parent_path().parent_path().extension() == ".app") {
                args.insert(args.begin(), {"/usr/bin/open", "-n", "-g", "-a", path_text(resolved.parent_path().parent_path().parent_path()), "--args"});
                started = run_process(args);
                launched_via_app = true;
            } else {
                args.insert(args.begin(), path_text(binary));
                started = detail::start_process(args, directory / "daemon.log");
            }
#else
            args.insert(args.begin(), path_text(binary));
            started = detail::start_process(args, directory / "daemon.log");
#endif
            if (started.code != 0) return result(started);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(startup_wait_ms);
            do {
                status = driver(binary, daemon_arguments("status"));
                if (status.code == 0) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            } while (std::chrono::steady_clock::now() < deadline);
            if (status.code != 0) {
                const std::string log_hint = launched_via_app
                    ? "macOS permission prompts or Console logs for CuaDriver.app"
                    : path_text(directory / "daemon.log.stderr");
                throw std::runtime_error("CUA startup is not ready yet. Check " + log_hint + "; background cua status can recheck without installing/restarting. " + status.error + status.output);
            }
            write_state(directory / "daemon.json", {{"binary", path_text(binary)}, {"version", report["version"]}, {"pid", daemon_pid(status.output)}});
            report["started"] = true;
        } else report["started"] = false;
        report["daemon"] = status.output;
        report["ok"] = true;
        return {.ok = true, .code = 0, .message = report.dump(2), .error = ""};
    } catch (const std::exception& error) { return failure(error); }
}
}
