#include "platform/teach/recording.hpp"
#include "core/atomic_file.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <mutex>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/capture/screenshot.hpp"
#include "platform/teach/event_stream.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <ApplicationServices/ApplicationServices.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#else
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#ifdef KISEKI_HAS_X11
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <cstdlib>
#endif
#endif

namespace kiseki::platform::teach {

namespace {

using Clock = std::chrono::steady_clock;

OperationResult ok(std::string message) {
    return OperationResult{
        .ok = true,
        .code = 0,
        .message = std::move(message),
        .error = "",
    };
}

OperationResult fail(std::string error) {
    return OperationResult{
        .ok = false,
        .code = 2,
        .message = "",
        .error = std::move(error),
    };
}

std::uint64_t elapsed_ms(Clock::time_point start) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

std::string utc_stamp() {
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &time);
#else
    gmtime_r(&time, &utc);
#endif
    std::ostringstream stream;
    stream << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return stream.str();
}

std::string file_stamp() {
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &time);
#else
    gmtime_r(&time, &utc);
#endif
    std::ostringstream stream;
    stream << std::put_time(&utc, "%Y%m%dT%H%M%SZ");
    return stream.str();
}

std::string frame_filename(std::size_t index) {
    std::ostringstream stream;
    stream << "frame_" << std::setw(6) << std::setfill('0') << index << ".bmp";
    return stream.str();
}

std::string video_keyframe_filename(std::size_t index) {
    std::ostringstream stream;
    stream << "video_frame_" << std::setw(6) << std::setfill('0') << index << ".jpg";
    return stream.str();
}

std::filesystem::path make_relative(const std::filesystem::path& root, const std::filesystem::path& path) {
    std::error_code error;
    const auto relative = std::filesystem::relative(path, root, error);
    if (error) {
        return path.filename();
    }
    return relative;
}

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

std::filesystem::path utf8_to_path(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

void restrict_file_mode(const std::filesystem::path& path) {
#ifndef _WIN32
    chmod(path.c_str(), 0600);
#else
    (void)path;
#endif
}

void ensure_private_dir(const std::filesystem::path& directory) {
    std::error_code ec;
    const bool existed = std::filesystem::exists(directory, ec);
    ec.clear();
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        throw std::runtime_error{"failed to create directory " + path_to_utf8(directory) + ": " + ec.message()};
    }
#ifndef _WIN32
    if (!existed) {
        chmod(directory.c_str(), 0700);
    }
#endif
}

void write_text_file(const std::filesystem::path& path, std::string_view text) {
    std::string error;
    if (!kiseki::core::write_file_atomically(path, text, error))
        throw std::runtime_error{error};
}

void write_json_file(const std::filesystem::path& path, const nlohmann::json& json) {
    write_text_file(path, json.dump(2) + "\n");
}

void require_unused_output(const std::filesystem::path& directory) {
    for (const char* name : {"manifest.json", "events.jsonl", "annotations.json", "frames.json",
                             "actions.json", "timeline.json", "SKILL.md", "keyframes", "video_keyframes"}) {
        const auto path = directory / name;
        const auto status = std::filesystem::symlink_status(path);
        if (!std::filesystem::exists(status)) continue;
        if (std::filesystem::is_directory(status) && std::filesystem::is_empty(path) &&
            (path.filename() == "keyframes" || path.filename() == "video_keyframes")) continue;
        throw std::runtime_error{"teach record would overwrite " + path_to_utf8(path)};
    }
}

std::filesystem::path absolute_path(const std::filesystem::path& path) {
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    return error ? path : absolute;
}

#ifdef _WIN32
std::string env_utf8(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
    if (size == 0) return {};
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    const DWORD copied = GetEnvironmentVariableW(name, wide.data(), size);
    if (copied == 0 || copied >= size) return {};
    wide.resize(copied);
    const int utf8_len =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) return {};
    std::string out(static_cast<std::size_t>(utf8_len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), utf8_len, nullptr, nullptr);
    return out;
}
#else
std::string posix_home_dir() {
    if (const char* home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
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

std::filesystem::path user_state_directory() {
#ifdef _WIN32
    if (const auto local_app_data = env_utf8(L"LOCALAPPDATA"); !local_app_data.empty()) {
        return utf8_to_path(local_app_data) / "KisekiInput";
    }
    if (const auto app_data = env_utf8(L"APPDATA"); !app_data.empty()) {
        return utf8_to_path(app_data) / "KisekiInput";
    }
    return std::filesystem::temp_directory_path() / "KisekiInput";
#elif defined(__APPLE__)
    if (const auto home = posix_home_dir(); !home.empty()) {
        return utf8_to_path(home) / "Library" / "Application Support" / "KisekiInput";
    }
    return std::filesystem::temp_directory_path() /
           ("kiseki-input-" + std::to_string(static_cast<unsigned long long>(geteuid())));
#else
    if (const char* state_home = std::getenv("XDG_STATE_HOME"); state_home != nullptr && state_home[0] == '/') {
        return std::filesystem::path{state_home} / "kiseki-input";
    }
    if (const auto home = posix_home_dir(); !home.empty()) {
        return utf8_to_path(home) / ".local" / "state" / "kiseki-input";
    }
    return std::filesystem::temp_directory_path() /
           ("kiseki-input-" + std::to_string(static_cast<unsigned long long>(geteuid())));
#endif
}

std::filesystem::path default_state_file() {
    return user_state_directory() / "teach-recording-state.json";
}

std::filesystem::path default_output_directory() {
    return std::filesystem::path{"artifacts"} / "teach" / ("teach-" + file_stamp());
}

std::filesystem::path default_stop_file(const std::filesystem::path& output_directory) {
    return output_directory / ".kiseki-teach-stop";
}

std::filesystem::path default_log_file(const std::filesystem::path& output_directory) {
    return output_directory / "recording-worker.log";
}

std::string path_string_for_arg(const std::filesystem::path& path) {
    return path_to_utf8(path);
}

struct ActiveRecording {
    bool valid = false;
    std::uint64_t pid = 0;
    std::filesystem::path output_directory;
    std::filesystem::path stop_file;
    std::filesystem::path log_file;
    std::filesystem::path state_file;
};

nlohmann::json read_json_file(const std::filesystem::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        throw std::runtime_error{"failed to open " + path_to_utf8(path)};
    }
    return nlohmann::json::parse(file);
}

bool path_strictly_inside(const std::filesystem::path& candidate, const std::filesystem::path& root) {
    std::error_code ec_a, ec_b;
    const auto resolved_root = std::filesystem::weakly_canonical(absolute_path(root), ec_a);
    const auto resolved_parent = std::filesystem::weakly_canonical(absolute_path(candidate).parent_path(), ec_b);
    if (ec_a || ec_b || candidate.filename().empty()) {
        return false;
    }
    const auto resolved_candidate = (resolved_parent / candidate.filename()).lexically_normal();
    const auto rel = resolved_candidate.lexically_relative(resolved_root);
    if (rel.empty() || rel.is_absolute()) {
        return false;
    }
    for (const auto& part : rel) {
        if (part == "..") return false;
    }
    return true;
}

ActiveRecording read_active_recording(const std::filesystem::path& state_file) {
    ActiveRecording active;
    active.state_file = state_file;
    if (!std::filesystem::exists(state_file)) {
        return active;
    }
    try {
        const auto json = read_json_file(state_file);
        if (!json.is_object()) {
            return active;
        }
        active.pid = json.value("pid", static_cast<std::uint64_t>(0));
        active.output_directory = utf8_to_path(json.value("outputDirectory", std::string{}));
        active.stop_file = utf8_to_path(json.value("stopFile", std::string{}));
        active.log_file = utf8_to_path(json.value("logFile", std::string{}));
        active.valid = active.pid != 0 && !active.output_directory.empty() && !active.stop_file.empty();
    } catch (...) {
        active.valid = false;
    }
    return active;
}

bool process_alive(std::uint64_t pid) {
    if (pid == 0) {
        return false;
    }
#ifdef _WIN32
    if (pid > std::numeric_limits<DWORD>::max()) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return false;
    }
    DWORD exit_code = 0;
    const bool alive = GetExitCodeProcess(process, &exit_code) != 0 && exit_code == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
#else
    if (pid > static_cast<std::uint64_t>(std::numeric_limits<pid_t>::max())) {
        return false;
    }
    // Only treat processes owned by this user as alive; EPERM indicates another user's PID (e.g., PID 1).
    return kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

bool remove_file_if_exists(const std::filesystem::path& path) {
    std::error_code error;
    return std::filesystem::remove(path, error);
}

void write_active_recording_state(
    const std::filesystem::path& state_file,
    std::uint64_t pid,
    const std::filesystem::path& output_directory,
    const std::filesystem::path& stop_file,
    const std::filesystem::path& log_file) {
    if (!state_file.parent_path().empty()) {
        ensure_private_dir(state_file.parent_path());
    }
    write_json_file(
        state_file,
        {
            {"schemaVersion", 1},
            {"kind", "kiseki-teach-active-recording"},
            {"pid", pid},
            {"outputDirectory", path_to_utf8(absolute_path(output_directory))},
            {"stopFile", path_to_utf8(absolute_path(stop_file))},
            {"logFile", path_to_utf8(absolute_path(log_file))},
            {"startedAtUtc", utc_stamp()},
        });
}

void cleanup_state_if_current(const std::filesystem::path& state_file, const std::filesystem::path& output_directory) {
    if (state_file.empty() || !std::filesystem::exists(state_file)) {
        return;
    }
    try {
        const auto active = read_active_recording(state_file);
        if (!active.valid) {
            remove_file_if_exists(state_file);
            return;
        }
        std::error_code error_a;
        std::error_code error_b;
        const auto active_output = std::filesystem::weakly_canonical(active.output_directory, error_a);
        const auto current_output = std::filesystem::weakly_canonical(output_directory, error_b);
        if (!error_a && !error_b && active_output == current_output) {
            remove_file_if_exists(state_file);
        }
    } catch (...) {
    }
}

std::filesystem::path current_executable_path() {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0) {
        throw std::runtime_error{"failed to resolve current executable path"};
    }
    buffer.resize(length);
    return std::filesystem::path{buffer};
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size + 1, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
        throw std::runtime_error{"failed to resolve current executable path"};
    }
    buffer.resize(std::char_traits<char>::length(buffer.c_str()));
    return std::filesystem::weakly_canonical(buffer);
#else
    std::array<char, 4096> buffer{};
    const auto length = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
    if (length <= 0) {
        throw std::runtime_error{"failed to resolve current executable path"};
    }
    return std::filesystem::path{std::string{buffer.data(), static_cast<std::size_t>(length)}};
#endif
}

#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view value) {
    if (value.empty()) {
        return {};
    }
    const int required = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), wide.data(), required);
    return wide;
}

std::wstring quote_windows_arg(const std::wstring& arg) {
    if (arg.empty()) {
        return L"\"\"";
    }
    bool needs_quotes = false;
    for (wchar_t c : arg) {
        if (c == L' ' || c == L'\t' || c == L'"') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) {
        return arg;
    }
    std::wstring quoted = L"\"";
    std::size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(c);
            backslashes = 0;
        } else {
            quoted.append(backslashes, L'\\');
            quoted.push_back(c);
            backslashes = 0;
        }
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}
#endif

std::filesystem::path find_absolute_tool(const std::string& name) {
#ifdef _WIN32
    const auto raw_path = env_utf8(L"PATH");
    if (raw_path.empty()) return {};
    std::istringstream stream{raw_path};
    std::string segment;
    const std::vector<std::string> candidates = name.ends_with(".exe")
        ? std::vector<std::string>{name}
        : std::vector<std::string>{name + ".exe", name};
    while (std::getline(stream, segment, ';')) {
        if (segment.size() >= 2 && segment.front() == '"' && segment.back() == '"') {
            segment = segment.substr(1, segment.size() - 2);
        }
        if (segment.empty()) continue;
        const auto dir = utf8_to_path(segment);
        if (!dir.is_absolute()) continue;
        for (const auto& candidate_name : candidates) {
            const auto candidate = dir / candidate_name;
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) {
                return candidate;
            }
        }
    }
    return {};
#else
    const char* raw_path = std::getenv("PATH");
    if (raw_path == nullptr) return {};
    std::istringstream stream{raw_path};
    std::string segment;
    while (std::getline(stream, segment, ':')) {
        if (segment.empty() || segment.front() != '/') continue;
        const auto candidate = std::filesystem::path{segment} / name;
        struct stat st {};
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }
    }
    return {};
#endif
}

int run_tool_process(const std::string& tool_name, const std::vector<std::string>& args) {
    for (const auto& arg : args) {
        if (arg.find('\0') != std::string::npos) {
            return 2;
        }
    }
    const auto binary = find_absolute_tool(tool_name);
    if (binary.empty()) {
        return 127;
    }
#ifdef _WIN32
    std::wstring command_line = quote_windows_arg(binary.wstring());
    for (const auto& arg : args) {
        command_line.push_back(L' ');
        command_line += quote_windows_arg(utf8_to_wide(arg));
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process_info{};
    const BOOL created = CreateProcessW(
        binary.wstring().c_str(),
        command_line.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &startup,
        &process_info);
    if (created == 0) {
        return 2;
    }
    WaitForSingleObject(process_info.hProcess, INFINITE);
    DWORD exit_code = 2;
    GetExitCodeProcess(process_info.hProcess, &exit_code);
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    return static_cast<int>(exit_code);
#else
    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(binary.string());
    argv_storage.insert(argv_storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& item : argv_storage) {
        argv.push_back(item.data());
    }
    argv.push_back(nullptr);

    pid_t pid = 0;
    const int err = posix_spawn(&pid, binary.c_str(), nullptr, nullptr, argv.data(), environ);
    if (err != 0) {
        return 2;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return 2;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 2;
#endif
}

std::filesystem::path default_transcribe_script_path() {
    try {
        const auto exe_dir = current_executable_path().parent_path();
        const std::vector<std::filesystem::path> candidates{
            exe_dir / ".." / "share" / "kiseki" / "tools" / "teach_transcribe.py",
            exe_dir / ".." / ".." / "tools" / "teach_transcribe.py",
            exe_dir / ".." / "tools" / "teach_transcribe.py",
            exe_dir / "tools" / "teach_transcribe.py",
        };
        for (const auto& candidate : candidates) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) {
                return std::filesystem::weakly_canonical(candidate, ec);
            }
        }
    } catch (...) {
    }
    return {};
}

std::vector<std::string> build_worker_args(
    const RecordOptions& options,
    const std::filesystem::path& output_directory,
    const std::filesystem::path& state_file,
    const std::filesystem::path& stop_file,
    const std::filesystem::path& staged_instruction_file) {
    std::vector<std::string> args{
        "teach",
        "record",
        "--worker",
        "--output",
        path_string_for_arg(output_directory),
        "--state-file",
        path_string_for_arg(state_file),
        "--stop-file",
        path_string_for_arg(stop_file),
        "--frame-interval-ms",
        std::to_string(options.frame_interval_ms),
        "--event-poll-ms",
        std::to_string(options.event_poll_ms),
        "--video-keyframe-interval-ms",
        std::to_string(options.video_keyframe_interval_ms),
        "--video-keyframe-max",
        std::to_string(options.video_keyframe_max),
    };
    if (options.duration_ms > 0) {
        args.push_back("--duration-ms");
        args.push_back(std::to_string(options.duration_ms));
    }
    if (options.no_video_keyframes) {
        args.push_back("--no-video-keyframes");
    }
    if (!options.title.empty()) {
        args.push_back("--title=" + options.title);
    }
    if (!staged_instruction_file.empty()) {
        args.push_back("--text-file");
        args.push_back(path_string_for_arg(staged_instruction_file));
    }
    if (!options.video_file.empty()) {
        args.push_back("--video-file");
        args.push_back(path_string_for_arg(options.video_file));
    }
    if (!options.audio_file.empty()) {
        args.push_back("--audio-file");
        args.push_back(path_string_for_arg(options.audio_file));
    }
    if (!options.transcript_file.empty()) {
        args.push_back("--transcript-file");
        args.push_back(path_string_for_arg(options.transcript_file));
    }
    return args;
}

std::uint64_t spawn_recording_worker(
    const RecordOptions& options,
    const std::filesystem::path& output_directory,
    const std::filesystem::path& state_file,
    const std::filesystem::path& stop_file,
    const std::filesystem::path& log_file) {
    const auto executable = current_executable_path();
    std::filesystem::path staged_instruction_file;
    if (!options.instruction_text.empty()) {
        staged_instruction_file = output_directory / "instruction.txt";
        write_text_file(staged_instruction_file, options.instruction_text);
    }
    const auto args = build_worker_args(options, output_directory, state_file, stop_file, staged_instruction_file);

#ifdef _WIN32
    std::wstring command_line = quote_windows_arg(executable.wstring());
    for (const auto& arg : args) {
        command_line.push_back(L' ');
        command_line += quote_windows_arg(utf8_to_wide(arg));
    }

    SECURITY_ATTRIBUTES security_attributes{};
    security_attributes.nLength = sizeof(security_attributes);
    security_attributes.bInheritHandle = TRUE;

    HANDLE log = CreateFileW(
        log_file.wstring().c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &security_attributes,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (log == INVALID_HANDLE_VALUE) {
        throw std::runtime_error{"failed to open recording worker log"};
    }
    SetHandleInformation(GetStdHandle(STD_INPUT_HANDLE), HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(GetStdHandle(STD_OUTPUT_HANDLE), HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(GetStdHandle(STD_ERROR_HANDLE), HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(
        L"NUL",
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &security_attributes,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nul == INVALID_HANDLE_VALUE ? GetStdHandle(STD_INPUT_HANDLE) : nul;
    startup.hStdOutput = log;
    startup.hStdError = log;

    PROCESS_INFORMATION process_information{};
    const BOOL created = CreateProcessW(
        executable.wstring().c_str(),
        command_line.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
        nullptr,
        nullptr,
        &startup,
        &process_information);
    if (nul != INVALID_HANDLE_VALUE) {
        CloseHandle(nul);
    }
    CloseHandle(log);
    if (created == 0) {
        throw std::runtime_error{"failed to start recording worker process"};
    }
    const std::uint64_t pid = process_information.dwProcessId;
    CloseHandle(process_information.hThread);
    CloseHandle(process_information.hProcess);
    return pid;
#else
    ensure_private_dir(log_file.parent_path());
    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(executable.string());
    argv_storage.insert(argv_storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& arg : argv_storage) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    const std::string exe_str = executable.string();
    const std::string log_str = log_file.string();

    int pid_pipe[2]{-1, -1};
    if (pipe(pid_pipe) != 0) {
        throw std::runtime_error{"failed to create worker pipe"};
    }
    fcntl(pid_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(pid_pipe[1], F_SETFD, FD_CLOEXEC);

    // Double-fork detached worker so it never becomes a zombie in the caller.
    const pid_t first = fork();
    if (first < 0) {
        close(pid_pipe[0]);
        close(pid_pipe[1]);
        throw std::runtime_error{"failed to fork recording worker process"};
    }
    if (first == 0) {
        close(pid_pipe[0]);
        if (setsid() < 0) {
            _exit(127);
        }
        const pid_t grandchild = fork();
        if (grandchild < 0) {
            _exit(127);
        }
        if (grandchild > 0) {
            static_cast<void>(write(pid_pipe[1], &grandchild, sizeof(grandchild)));
            close(pid_pipe[1]);
            _exit(0);
        }
        close(pid_pipe[1]);
        const int null_fd = open("/dev/null", O_RDONLY);
        const int log_fd = open(log_str.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
        if (null_fd >= 0) {
            dup2(null_fd, STDIN_FILENO);
            if (null_fd > STDERR_FILENO) close(null_fd);
        }
        if (log_fd >= 0) {
            dup2(log_fd, STDOUT_FILENO);
            dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) close(log_fd);
        }
        execv(exe_str.c_str(), argv.data());
        _exit(127);
    }
    close(pid_pipe[1]);
    pid_t worker_pid = 0;
    const ssize_t got = read(pid_pipe[0], &worker_pid, sizeof(worker_pid));
    close(pid_pipe[0]);
    int status = 0;
    while (waitpid(first, &status, 0) < 0 && errno == EINTR) {}
    if (got != static_cast<ssize_t>(sizeof(worker_pid)) || worker_pid <= 0) {
        throw std::runtime_error{"failed to launch detached recording worker process"};
    }
    return static_cast<std::uint64_t>(worker_pid);
#endif
}

OperationResult stop_active_recording(const ActiveRecording& active, std::uint32_t timeout_ms) {
    try {
        if (!path_strictly_inside(active.stop_file, active.output_directory)) {
            return fail("refusing to write stop request outside active recording bundle directory");
        }
        std::error_code sym_ec;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(active.stop_file, sym_ec))) {
            return fail("refusing to write stop request through symlink");
        }
        if (!active.stop_file.parent_path().empty()) {
            ensure_private_dir(active.stop_file.parent_path());
        }
        write_json_file(
            active.stop_file,
            {
                {"schemaVersion", 1},
                {"kind", "kiseki-teach-stop-request"},
                {"requestedAtUtc", utc_stamp()},
            });
    } catch (const std::exception& error) {
        return fail(std::string{"failed to write teach recording stop request: "} + error.what());
    }

    const auto started = Clock::now();
    const auto timeout = std::chrono::milliseconds{timeout_ms == 0 ? 30000 : timeout_ms};
    while (Clock::now() - started <= timeout) {
        if (!std::filesystem::exists(active.state_file) || !process_alive(active.pid)) {
            cleanup_state_if_current(active.state_file, active.output_directory);
            if (!std::filesystem::is_regular_file(active.output_directory / "manifest.json"))
                return fail("recording worker stopped without a completed bundle; log=" + path_to_utf8(active.log_file));
            return ok("stopped teaching recording " + path_to_utf8(active.output_directory));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    return fail(
        "stop requested but teaching recording did not finalize before timeout; output=" +
        path_to_utf8(active.output_directory) + " log=" + path_to_utf8(active.log_file));
}

std::optional<std::filesystem::path> copy_media_file(
    const std::filesystem::path& source,
    const std::filesystem::path& session_directory,
    const char* manifest_key,
    nlohmann::json& manifest) {
    if (source.empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec)) {
        throw std::runtime_error{"media file does not exist or is not a regular file: " + path_to_utf8(source)};
    }

    const auto media_directory = session_directory / "media";
    ensure_private_dir(media_directory);
    const auto destination = media_directory / source.filename();
    std::filesystem::copy_file(source, destination, std::filesystem::copy_options::overwrite_existing);
    restrict_file_mode(destination);
    manifest["media"][manifest_key] = make_relative(session_directory, destination).generic_string();
    return destination;
}

nlohmann::json empty_annotations() {
    return {
        {"schemaVersion", 1},
        {"annotations", nlohmann::json::array()},
    };
}

void append_event(
    nlohmann::json event,
    std::ofstream& events_file,
    nlohmann::json& event_index,
    std::size_t& index) {
    event["index"] = index;
    events_file << event.dump() << '\n';
    event_index.push_back(std::move(event));
    ++index;
}

class NativeEventSampler {
public:
    NativeEventSampler() = default;
    NativeEventSampler(const NativeEventSampler&) = delete;
    NativeEventSampler& operator=(const NativeEventSampler&) = delete;

    ~NativeEventSampler() {
#if !defined(_WIN32) && !defined(__APPLE__) && defined(KISEKI_HAS_X11)
        if (display_ != nullptr) {
            XCloseDisplay(display_);
        }
#endif
    }

    std::optional<std::string> initialize() {
#ifdef _WIN32
        key_states_.fill(false);
        button_states_.fill(false);
        POINT point{};
        if (GetCursorPos(&point) != 0) {
            last_x_ = point.x;
            last_y_ = point.y;
            has_mouse_ = true;
        }
        return std::nullopt;
#elif defined(__APPLE__)
        key_states_.fill(false);
        button_states_.fill(false);
        const auto point = current_mouse_position();
        if (point) {
            last_x_ = point->first;
            last_y_ = point->second;
            has_mouse_ = true;
        }
        return std::nullopt;
#else
#ifdef KISEKI_HAS_X11
        display_ = XOpenDisplay(nullptr);
        if (display_ == nullptr) {
            return "XOpenDisplay failed; recording only captured keyframes";
        }
        root_ = DefaultRootWindow(display_);
        key_states_.fill(false);
        button_states_.fill(false);
        return std::nullopt;
#else
        return "native input event sampling was not compiled for this platform";
#endif
#endif
    }

    std::vector<nlohmann::json> poll(std::uint64_t timestamp_ms) {
        std::vector<nlohmann::json> events;
        poll_mouse(timestamp_ms, events);
        poll_buttons(timestamp_ms, events);
        poll_keys(timestamp_ms, events);
        return events;
    }

    std::optional<std::pair<int, int>> last_mouse_position() const {
        if (!has_mouse_) {
            return std::nullopt;
        }
        return std::pair<int, int>{last_x_, last_y_};
    }

private:
    void push_mouse_move(std::uint64_t timestamp_ms, int x, int y, std::vector<nlohmann::json>& events) {
        if (has_mouse_ && x == last_x_ && y == last_y_) {
            return;
        }
        has_mouse_ = true;
        last_x_ = x;
        last_y_ = y;
        events.push_back({
            {"timestampMs", timestamp_ms},
            {"type", "mouse_move"},
            {"x", x},
            {"y", y},
        });
    }

    void push_button(
        std::uint64_t timestamp_ms,
        std::size_t index,
        std::string_view button,
        bool down,
        std::vector<nlohmann::json>& events) {
        if (button_states_[index] == down) {
            return;
        }
        button_states_[index] = down;
        events.push_back({
            {"timestampMs", timestamp_ms},
            {"type", "mouse_button"},
            {"button", button},
            {"state", down ? "down" : "up"},
        });
    }

    void push_key(
        std::uint64_t timestamp_ms,
        std::size_t key_code,
        std::string key_name,
        bool down,
        std::vector<nlohmann::json>& events) {
        if (key_states_[key_code] == down) {
            return;
        }
        key_states_[key_code] = down;
        nlohmann::json event{
            {"timestampMs", timestamp_ms},
            {"type", "key"},
            {"keyCode", key_code},
            {"state", down ? "down" : "up"},
        };
        if (!key_name.empty()) {
            event["key"] = std::move(key_name);
        }
        events.push_back(std::move(event));
    }

    void poll_mouse(std::uint64_t timestamp_ms, std::vector<nlohmann::json>& events) {
#ifdef _WIN32
        POINT point{};
        if (GetCursorPos(&point) != 0) {
            push_mouse_move(timestamp_ms, point.x, point.y, events);
        }
#elif defined(__APPLE__)
        const auto point = current_mouse_position();
        if (point) {
            push_mouse_move(timestamp_ms, point->first, point->second, events);
        }
#else
#ifdef KISEKI_HAS_X11
        if (display_ == nullptr) {
            return;
        }
        Window root_return{};
        Window child_return{};
        int root_x = 0;
        int root_y = 0;
        int win_x = 0;
        int win_y = 0;
        unsigned int mask = 0;
        if (XQueryPointer(display_, root_, &root_return, &child_return, &root_x, &root_y, &win_x, &win_y, &mask) != 0) {
            push_mouse_move(timestamp_ms, root_x, root_y, events);
        }
#endif
#endif
    }

    void poll_buttons(std::uint64_t timestamp_ms, std::vector<nlohmann::json>& events) {
#ifdef _WIN32
        push_button(timestamp_ms, 0, "left", (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0, events);
        push_button(timestamp_ms, 1, "right", (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0, events);
        push_button(timestamp_ms, 2, "middle", (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0, events);
#elif defined(__APPLE__)
        push_button(timestamp_ms, 0, "left", CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, kCGMouseButtonLeft), events);
        push_button(timestamp_ms, 1, "right", CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, kCGMouseButtonRight), events);
        push_button(timestamp_ms, 2, "middle", CGEventSourceButtonState(kCGEventSourceStateHIDSystemState, kCGMouseButtonCenter), events);
#else
#ifdef KISEKI_HAS_X11
        if (display_ == nullptr) {
            return;
        }
        Window root_return{};
        Window child_return{};
        int root_x = 0;
        int root_y = 0;
        int win_x = 0;
        int win_y = 0;
        unsigned int mask = 0;
        if (XQueryPointer(display_, root_, &root_return, &child_return, &root_x, &root_y, &win_x, &win_y, &mask) != 0) {
            push_button(timestamp_ms, 0, "left", (mask & Button1Mask) != 0, events);
            push_button(timestamp_ms, 1, "middle", (mask & Button2Mask) != 0, events);
            push_button(timestamp_ms, 2, "right", (mask & Button3Mask) != 0, events);
        }
#endif
#endif
    }

    void poll_keys(std::uint64_t timestamp_ms, std::vector<nlohmann::json>& events) {
#ifdef _WIN32
        for (std::size_t code = 1; code < key_states_.size(); ++code) {
            const bool down = (GetAsyncKeyState(static_cast<int>(code)) & 0x8000) != 0;
            push_key(timestamp_ms, code, windows_key_name(static_cast<unsigned int>(code)), down, events);
        }
#elif defined(__APPLE__)
        for (std::size_t code = 0; code < 128; ++code) {
            const bool down = CGEventSourceKeyState(kCGEventSourceStateHIDSystemState, static_cast<CGKeyCode>(code));
            push_key(timestamp_ms, code, "", down, events);
        }
#else
#ifdef KISEKI_HAS_X11
        if (display_ == nullptr) {
            return;
        }
        char keys[32]{};
        XQueryKeymap(display_, keys);
        for (std::size_t code = 8; code < 256; ++code) {
            const bool down = (keys[code / 8] & (1 << (code % 8))) != 0;
            std::string name;
            if (down != key_states_[code]) {
                const KeySym symbol = XkbKeycodeToKeysym(display_, static_cast<KeyCode>(code), 0, 0);
                if (const char* symbol_name = XKeysymToString(symbol); symbol_name != nullptr) {
                    name = symbol_name;
                }
            }
            push_key(timestamp_ms, code, std::move(name), down, events);
        }
#endif
#endif
    }

#ifdef __APPLE__
    std::optional<std::pair<int, int>> current_mouse_position() {
        CGEventRef event = CGEventCreate(nullptr);
        if (event == nullptr) {
            return std::nullopt;
        }
        const CGPoint point = CGEventGetLocation(event);
        CFRelease(event);
        return std::pair<int, int>{static_cast<int>(point.x), static_cast<int>(point.y)};
    }
#endif

#ifdef _WIN32
    std::string windows_key_name(unsigned int code) {
        UINT scan_code = MapVirtualKeyW(code, MAPVK_VK_TO_VSC);
        switch (code) {
        case VK_LEFT:
        case VK_UP:
        case VK_RIGHT:
        case VK_DOWN:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_END:
        case VK_HOME:
        case VK_INSERT:
        case VK_DELETE:
        case VK_DIVIDE:
        case VK_NUMLOCK:
            scan_code |= 0x100;
            break;
        default:
            break;
        }

        wchar_t name[128]{};
        const int length = GetKeyNameTextW(static_cast<LONG>(scan_code << 16), name, 128);
        if (length <= 0) {
            return {};
        }

        int required = WideCharToMultiByte(CP_UTF8, 0, name, length, nullptr, 0, nullptr, nullptr);
        if (required <= 0) {
            return {};
        }
        std::string utf8(static_cast<std::size_t>(required), '\0');
        WideCharToMultiByte(CP_UTF8, 0, name, length, utf8.data(), required, nullptr, nullptr);
        return utf8;
    }
#endif

    std::array<bool, 256> key_states_{};
    std::array<bool, 3> button_states_{};
    int last_x_ = 0;
    int last_y_ = 0;
    bool has_mouse_ = false;

#if !defined(_WIN32) && !defined(__APPLE__) && defined(KISEKI_HAS_X11)
    Display* display_ = nullptr;
    Window root_{};
#endif
};

// Explicitly incomplete fallback, still received independently of screenshots.
class PollingEventStream {
  public:
    PollingEventStream(Clock::time_point start, std::uint32_t interval) {
        std::promise<void> ready;
        auto started = ready.get_future();
        worker_ = std::thread([this, start, interval, ready = std::move(ready)]() mutable {
            NativeEventSampler sampler;
            const auto warning = sampler.initialize();
            {
                std::lock_guard lock{mutex_};
                if (warning)
                    queue_.push_back({{"timestampMs", elapsed_ms(start)},
                                      {"type", "recorder_status"},
                                      {"level", "warning"},
                                      {"message", *warning}});
            }
            ready.set_value();
            auto next = Clock::now();
            while (!stop_) {
                auto events = sampler.poll(elapsed_ms(start));
                {
                    std::lock_guard lock{mutex_};
                    for (auto &event : events) {
                        event["source"] = "state-polling";
                        queue_.push_back(std::move(event));
                    }
                    mouse_ = sampler.last_mouse_position();
                }
                next = std::max(next + std::chrono::milliseconds(interval), Clock::now());
                while (!stop_ && Clock::now() < next)
                    std::this_thread::sleep_until(std::min(next, Clock::now() + std::chrono::milliseconds(25)));
            }
        });
        started.get();
    }
    ~PollingEventStream() {
        stop();
    }
    void stop() {
        stop_ = true;
        if (worker_.joinable())
            worker_.join();
    }
    std::vector<nlohmann::json> drain() {
        std::lock_guard lock{mutex_};
        std::vector<nlohmann::json> result;
        result.swap(queue_);
        return result;
    }
    std::optional<std::pair<int, int>> last_mouse_position() {
        std::lock_guard lock{mutex_};
        return mouse_;
    }

  private:
    std::atomic<bool> stop_{false};
    std::thread worker_;
    std::mutex mutex_;
    std::vector<nlohmann::json> queue_;
    std::optional<std::pair<int, int>> mouse_;
};

void write_skill_file(
    const std::filesystem::path& path,
    const std::string& title,
    const std::string& instruction_text,
    std::size_t frame_count,
    std::size_t keyframe_count,
    std::size_t event_count) {
    std::string clean_title = title.empty() ? "Recorded Kiseki Teaching" : title;
    for (char& c : clean_title) {
        if (c == '\r' || c == '\n') c = ' ';
    }

    std::ostringstream file;
    file << "# " << clean_title << "\n\n";
    file << "This teaching bundle follows the action-sequence plus keyframe design: do not send a full video to a model when `actions.json`, `timeline.json`, and selected keyframes are enough.\n\n";
    file << "## Inputs\n\n";
    file << "- Manifest: `manifest.json`\n";
    file << "- Frames index: `frames.json` (" << frame_count << " captured frames)\n";
    file << "- Actions: `actions.json` (" << event_count << " actions/events)\n";
    file << "- Timeline: `timeline.json`\n";
    file << "- Raw events: `events.jsonl` (" << event_count << " events)\n";
    file << "- Selected keyframes: `keyframes/` (" << keyframe_count << " selected from captured frames)\n";
    file << "- Human annotations: `annotations.json`\n\n";
    if (!instruction_text.empty()) {
        file << "## Human Instruction\n\n";
        file << instruction_text << "\n\n";
    }
    file << "## Agent Reading Order\n\n";
    file << "1. Read `manifest.json` for artifact paths and capture settings.\n";
    file << "2. Read `instruction.txt` when present for the human teaching text.\n";
    file << "3. Read `actions.json` first; it is the compact action source of truth.\n";
    file << "4. Read `timeline.json` to align actions with selected keyframes.\n";
    file << "5. Inspect only the keyframes listed in `manifest.json` unless more visual detail is needed from `frames.json`.\n";
    file << "6. Apply `annotations.json` as frame/action-specific guidance.\n";
    file << "7. To turn this recording into a reusable Codex skill, use the repo skill `kiseki-teach-recording` and follow `references/skill-generation.md`; helper scripts validate and scaffold, while the LLM agent performs semantic compilation.\n";
    write_text_file(path, file.str());
}

struct FrameRecord {
    std::size_t index = 0;
    std::uint64_t timestamp_ms = 0;
    std::filesystem::path path;
    int width = 0;
    int height = 0;
    std::optional<std::pair<int, int>> mouse;
    std::optional<CaptureCoordinates> coordinates;
};

bool is_anchor_event(const nlohmann::json& event) {
    const auto type = event.value("type", std::string{});
    if (type == "mouse_button" || type == "mouse_wheel") {
        return true;
    }
    if (type == "key") {
        const auto state = event.value("state", std::string{});
        return state == "down";
    }
    return false;
}

std::optional<std::size_t> nearest_frame_at_or_before(
    const std::vector<FrameRecord>& frames,
    std::uint64_t timestamp_ms) {
    if (frames.empty()) {
        return std::nullopt;
    }
    // Frames are appended in monotonic capture order. Choose the last
    // matching frame even when several share the same timestamp.
    const auto next = std::upper_bound(frames.begin(), frames.end(), timestamp_ms,
        [](std::uint64_t time, const FrameRecord& frame) { return time < frame.timestamp_ms; });
    return next == frames.begin() ? 0 : static_cast<std::size_t>(next - frames.begin() - 1);
}

std::map<std::size_t, std::string> select_keyframes(
    const std::vector<FrameRecord>& frames,
    const nlohmann::json& events,
    std::uint32_t minimum_interval_ms) {
    std::map<std::size_t, std::string> selected;
    if (frames.empty()) {
        return selected;
    }

    selected.emplace(0, "start");
    for (const auto& event : events) {
        if (!is_anchor_event(event)) {
            continue;
        }
        const auto frame_index = nearest_frame_at_or_before(frames, event.value("timestampMs", static_cast<std::uint64_t>(0)));
        if (!frame_index) {
            continue;
        }
        selected.emplace(*frame_index, "action-anchor");
    }

    const std::uint64_t interval = std::max<std::uint32_t>(minimum_interval_ms, 1);
    for (std::size_t index = 0; index < frames.size(); ++index) {
        const auto next = selected.lower_bound(index);
        const auto timestamp = frames[index].timestamp_ms;
        if (next != selected.end() && frames[next->first].timestamp_ms - timestamp < interval) continue;
        if (next != selected.begin() && timestamp - frames[std::prev(next)->first].timestamp_ms < interval) continue;
        selected.emplace_hint(next, index, "interval");
    }
    return selected;
}

nlohmann::json frame_to_json(const FrameRecord& frame, const std::filesystem::path& root) {
    nlohmann::json json{
        {"index", frame.index},
        {"timestampMs", frame.timestamp_ms},
        {"path", make_relative(root, frame.path).generic_string()},
        {"width", frame.width},
        {"height", frame.height},
    };
    if (frame.coordinates) {
        const auto &c = *frame.coordinates;
        json["coordinates"] = {{"space", c.space},
                               {"originX", c.origin_x},
                               {"originY", c.origin_y},
                               {"width", c.width},
                               {"height", c.height},
                               {"pixelsPerUnitX", c.pixels_per_unit_x},
                               {"pixelsPerUnitY", c.pixels_per_unit_y},
                               {"imageOrigin", "top-left"}};
    }
    if (frame.mouse) {
        json["mouse"] = {frame.mouse->first, frame.mouse->second};
        if (frame.width > 0 && frame.height > 0) {
            const double x = frame.coordinates ? (frame.mouse->first - frame.coordinates->origin_x) *
                                                     frame.coordinates->pixels_per_unit_x
                                               : frame.mouse->first;
            const double y = frame.coordinates ? (frame.mouse->second - frame.coordinates->origin_y) *
                                                     frame.coordinates->pixels_per_unit_y
                                               : frame.mouse->second;
            json["mousePixels"] = {x, y};
            json["mouseNorm"] = {std::round(x / frame.width * 10000.0) / 10000.0,
                                 std::round(y / frame.height * 10000.0) / 10000.0};
        }
    }
    return json;
}

nlohmann::json actions_from_events(const nlohmann::json& events) {
    nlohmann::json actions = nlohmann::json::array();
    for (const auto& event : events) {
        nlohmann::json action = event;
        action["actionIndex"] = actions.size();
        if (!action.contains("timestampMs")) {
            action["timestampMs"] = 0;
        }
        actions.push_back(std::move(action));
    }
    return actions;
}

std::string lowercase_extension(const std::filesystem::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(std::tolower(value));
    });
    return extension;
}

bool is_video_file(const std::filesystem::path& path) {
    const auto extension = lowercase_extension(path);
    return extension == ".mp4" || extension == ".mov" || extension == ".mkv" || extension == ".webm" ||
           extension == ".avi" || extension == ".m4v";
}

std::vector<std::uint64_t> selected_video_timestamps(
    const std::vector<FrameRecord>& frames,
    const std::map<std::size_t, std::string>& selected,
    std::uint32_t max_frames) {
    std::vector<std::uint64_t> timestamps;
    for (const auto& [index, reason] : selected) {
        (void)reason;
        if (index < frames.size()) {
            timestamps.push_back(frames[index].timestamp_ms);
        }
    }
    if (max_frames == 0 || timestamps.size() <= max_frames) {
        return timestamps;
    }
    if (max_frames == 1) {
        return {timestamps.front()};
    }

    std::vector<std::uint64_t> limited;
    limited.reserve(max_frames);
    for (std::uint32_t i = 0; i < max_frames; ++i) {
        const auto source_index = static_cast<std::size_t>(
            std::round((static_cast<double>(i) / static_cast<double>(max_frames - 1)) * static_cast<double>(timestamps.size() - 1)));
        if (limited.empty() || limited.back() != timestamps[source_index]) {
            limited.push_back(timestamps[source_index]);
        }
    }
    return limited;
}

nlohmann::json extract_video_keyframes(
    const std::filesystem::path& video_path,
    const std::filesystem::path& session_directory,
    const std::vector<std::uint64_t>& timestamps_ms) {
    nlohmann::json extraction{
        {"schemaVersion", 1},
        {"source", make_relative(session_directory, video_path).generic_string()},
        {"tool", "ffmpeg"},
        {"frames", nlohmann::json::array()},
        {"warnings", nlohmann::json::array()},
    };
    if (timestamps_ms.empty()) {
        extraction["warnings"].push_back("no selected frame timestamps were available for video keyframe extraction");
        return extraction;
    }

    const auto output_directory = session_directory / "video_keyframes";
    ensure_private_dir(output_directory);
    for (std::size_t index = 0; index < timestamps_ms.size(); ++index) {
        const auto output_path = output_directory / video_keyframe_filename(index);
        const double seconds = static_cast<double>(timestamps_ms[index]) / 1000.0;
        std::ostringstream seconds_stream;
        seconds_stream << std::fixed << std::setprecision(3) << seconds;
        const int code = run_tool_process(
            "ffmpeg",
            {
                "-hide_banner",
                "-loglevel",
                "error",
                "-y",
                "-ss",
                seconds_stream.str(),
                "-i",
                path_to_utf8(video_path),
                "-frames:v",
                "1",
                "-q:v",
                "3",
                path_to_utf8(output_path),
            });
        if (code != 0 || !std::filesystem::exists(output_path)) {
            extraction["warnings"].push_back(
                "ffmpeg could not extract a video keyframe at " + seconds_stream.str() +
                "s; install ffmpeg or disable extraction with --no-video-keyframes");
            break;
        }
        restrict_file_mode(output_path);
        extraction["frames"].push_back({
            {"index", index},
            {"timestampMs", timestamps_ms[index]},
            {"path", make_relative(session_directory, output_path).generic_string()},
        });
    }
    return extraction;
}

// Keep manifest-selected reads and the annotation write inside the session,
// following the same relative-path rules as the bundle validator.
std::filesystem::path bundle_file(const std::filesystem::path& root, std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    const auto relative = utf8_to_path(name);
    if (relative.empty() || relative.has_root_path() || name.find('\0') != std::string::npos)
        throw std::runtime_error{"invalid recording file path: " + name};
    auto path = root;
    for (const auto& component : relative) {
        path /= component;
        if (component == ".." || std::filesystem::is_symlink(path))
            throw std::runtime_error{"invalid recording file path: " + name};
    }
    return path;
}

nlohmann::json read_annotations(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path)) {
        return empty_annotations();
    }

    std::ifstream file{path, std::ios::binary};
    if (!file) {
        throw std::runtime_error{"failed to open " + path.string()};
    }
    nlohmann::json json = nlohmann::json::parse(file);
    if (!json.is_object() || !json.contains("annotations") || !json.at("annotations").is_array()) {
        throw std::runtime_error{"annotations.json has invalid shape"};
    }
    if (!json.contains("schemaVersion")) {
        json["schemaVersion"] = 1;
    }
    return json;
}

std::filesystem::path default_python() {
#ifdef _WIN32
    return "python";
#else
    return "python3";
#endif
}

OperationResult run_recording_worker_session(const RecordOptions& options) {
#if !defined(_WIN32) && !defined(__APPLE__) && defined(KISEKI_HAS_X11)
    // This detached CLI worker has not opened a Display yet. Event reception and
    // screenshots use Xlib concurrently, so initialize its locks before either.
    static const bool xlib_threads_ready = XInitThreads() != 0;
    if (!xlib_threads_ready) return fail("XInitThreads failed; threaded recording cannot start");
#endif
    const auto output_directory = options.output_directory.empty() ? default_output_directory() : options.output_directory;
    const auto state_file = options.state_file.empty() ? default_state_file() : options.state_file;
    const auto stop_file = options.stop_file.empty() ? default_stop_file(output_directory) : options.stop_file;

    if (options.frame_interval_ms == 0) {
        return fail("teach record frame-interval-ms must be greater than zero");
    }
    if (options.event_poll_ms == 0) {
        return fail("teach record event-poll-ms must be greater than zero");
    }
    if (options.video_keyframe_interval_ms == 0) {
        return fail("teach record video-keyframe-interval-ms must be greater than zero");
    }

    struct StateCleanupGuard {
        const std::filesystem::path& state;
        const std::filesystem::path& output;
        ~StateCleanupGuard() { cleanup_state_if_current(state, output); }
    } cleanup_guard{state_file, output_directory};

    try {
        ensure_private_dir(output_directory);
        require_unused_output(output_directory);
        ensure_private_dir(output_directory / "keyframes");
        remove_file_if_exists(stop_file);

        nlohmann::json manifest{
            {"schemaVersion", 2},
            {"kind", "kiseki-teach-recording"},
            {"format", "agivar-style-action-keyframe-bundle"},
            {"title", options.title},
            {"createdAtUtc", utc_stamp()},
            {"recordingControl", options.duration_ms > 0 ? "duration-or-stop-file" : "stop-file"},
            {"maxDurationMs", options.duration_ms},
            {"frameIntervalMs", options.frame_interval_ms},
            {"eventPollMs", options.event_poll_ms},
            {"videoKeyframeIntervalMs", options.video_keyframe_interval_ms},
            {"frameFormat", "bmp"},
            {"framesFile", "frames.json"},
            {"actionsFile", "actions.json"},
            {"eventsFile", "events.jsonl"},
            {"timelineFile", "timeline.json"},
            {"annotationsFile", "annotations.json"},
            {"keyframes", nlohmann::json::array()},
            {"media", nlohmann::json::object()},
            {"warnings", nlohmann::json::array()},
        };

        if (!options.instruction_text.empty()) {
            const auto instruction_path = output_directory / "instruction.txt";
            write_text_file(instruction_path, options.instruction_text);
            manifest["instructionFile"] = "instruction.txt";
        }

        const auto copied_video = copy_media_file(options.video_file, output_directory, "video", manifest);
        copy_media_file(options.audio_file, output_directory, "audio", manifest);
        if (!options.transcript_file.empty()) {
            copy_media_file(options.transcript_file, output_directory, "transcript", manifest);
        }

        write_json_file(output_directory / "annotations.json", empty_annotations());

        const auto events_path = output_directory / "events.jsonl";
        std::ofstream events_file{events_path, std::ios::binary | std::ios::trunc};
        if (!events_file) {
            return fail("failed to open events.jsonl");
        }
        restrict_file_mode(events_path);

        nlohmann::json event_index = nlohmann::json::array();
        std::vector<FrameRecord> frames;
        std::size_t event_count = 0;

        const auto start = Clock::now();
        NativeEventStream stream{start};
        std::unique_ptr<PollingEventStream> fallback;
        if (const auto warning = stream.initialize(); warning) {
            stream.stop();
            const auto message =
                *warning + "; using incomplete state-polling fallback: short taps, wheel and repeat may be missing";
            manifest["warnings"].push_back(message);
            append_event({{"timestampMs", elapsed_ms(start)},
                          {"type", "recorder_status"},
                          {"level", "warning"},
                          {"message", message}},
                         events_file, event_index, event_count);
            fallback = std::make_unique<PollingEventStream>(start, options.event_poll_ms);
        }
        manifest["eventSource"] = fallback ? "state-polling" : stream.source();
        manifest["eventCaptureMode"] = fallback ? "incomplete-polling-fallback" : "native-event-stream";
        manifest["eventReceptionThread"] = "independent-of-screenshots";
        const auto drain_events = [&] { return fallback ? fallback->drain() : stream.drain(); };
        const auto mouse_position = [&] {
            return fallback ? fallback->last_mouse_position() : stream.last_mouse_position();
        };
        auto next_frame = Clock::now();
        auto next_event = Clock::now();
        const auto stop_at = options.duration_ms > 0
            ? std::optional<Clock::time_point>{start + std::chrono::milliseconds{options.duration_ms}}
            : std::nullopt;

        while (true) {
            const auto now = Clock::now();
            if (std::filesystem::exists(stop_file)) {
                break;
            }
            if (stop_at && now >= *stop_at) {
                break;
            }

            const auto timestamp = elapsed_ms(start);
            if (now >= next_event) {
                for (auto &event : drain_events()) {
                    append_event(std::move(event), events_file, event_index, event_count);
                }
                next_event = std::max(next_event + std::chrono::milliseconds{options.event_poll_ms}, Clock::now());
            }

            if (now >= next_frame) {
                const auto frame_index = frames.size();
                const auto frame_path = output_directory / "keyframes" / frame_filename(frame_index);
                const auto frame_mouse = mouse_position();
                const auto capture = kiseki::platform::capture::capture_desktop_bmp(frame_path);
                if (!capture.ok) {
                    return fail(capture.error);
                }
                restrict_file_mode(frame_path);
                frames.push_back(FrameRecord{
                    .index = frame_index,
                    .timestamp_ms = timestamp,
                    .path = frame_path,
                    .width = capture.width,
                    .height = capture.height,
                    .mouse = frame_mouse,
                    .coordinates = capture.coordinates,
                });
                next_frame = std::max(next_frame + std::chrono::milliseconds{options.frame_interval_ms}, Clock::now());
            }

            auto sleep_until = std::min(next_frame, next_event);
            if (stop_at) {
                sleep_until = std::min(sleep_until, *stop_at);
            }
            const auto stop_poll = Clock::now() + std::chrono::milliseconds{100};
            sleep_until = std::min(sleep_until, stop_poll);
            if (sleep_until > Clock::now()) {
                std::this_thread::sleep_until(sleep_until);
            }
        }

        if (fallback)
            fallback->stop();
        stream.stop();
        const auto actual_duration_ms = elapsed_ms(start);
        for (auto &event : drain_events()) {
            append_event(std::move(event), events_file, event_index, event_count);
        }
        append_event(
            {
                {"timestampMs", actual_duration_ms},
                {"type", "recorder_status"},
                {"level", "info"},
                {"message", std::filesystem::exists(stop_file) ? "stop requested" : "duration reached"},
            },
            events_file,
            event_index,
            event_count);
        events_file.close();
        if (!events_file)
            throw std::runtime_error{"failed to finish events.jsonl"};

        const auto selected = select_keyframes(frames, event_index, options.video_keyframe_interval_ms);
        nlohmann::json frames_json{
            {"schemaVersion", 1},
            {"frameFormat", "bmp"},
            {"frames", nlohmann::json::array()},
        };
        for (const auto& frame : frames) {
            frames_json["frames"].push_back(frame_to_json(frame, output_directory));
        }

        nlohmann::json actions_json{
            {"schemaVersion", 1},
            {"actions", actions_from_events(event_index)},
        };

        nlohmann::json timeline{
            {"schemaVersion", 2},
            {"durationMs", actual_duration_ms},
            {"items", nlohmann::json::array()},
        };
        for (const auto& [frame_index, reason] : selected) {
            if (frame_index >= frames.size()) {
                continue;
            }
            auto frame_json = frame_to_json(frames[frame_index], output_directory);
            frame_json["selectionReason"] = reason;
            manifest["keyframes"].push_back(frame_json);
            timeline["items"].push_back({
                {"kind", "keyframe"},
                {"timestampMs", frames[frame_index].timestamp_ms},
                {"frameIndex", frame_index},
                {"path", make_relative(output_directory, frames[frame_index].path).generic_string()},
                {"selectionReason", reason},
            });
        }
        for (const auto& action : actions_json["actions"]) {
            timeline["items"].push_back({
                {"kind", "action"},
                {"timestampMs", action.value("timestampMs", std::uint64_t{0})},
                {"actionIndex", action.value("actionIndex", std::uint64_t{0})},
                {"eventIndex", action.value("index", std::uint64_t{0})},
                {"type", action.value("type", "")},
            });
        }
        std::stable_sort(timeline["items"].begin(), timeline["items"].end(), [](const nlohmann::json& left, const nlohmann::json& right) {
            const auto left_ts = left.value("timestampMs", std::uint64_t{0});
            const auto right_ts = right.value("timestampMs", std::uint64_t{0});
            if (left_ts != right_ts) {
                return left_ts < right_ts;
            }
            return left.value("kind", std::string{}) == "keyframe" && right.value("kind", std::string{}) != "keyframe";
        });

        if (copied_video && is_video_file(*copied_video) && !options.no_video_keyframes) {
            auto timestamps = selected_video_timestamps(frames, selected, options.video_keyframe_max);
            auto extraction = extract_video_keyframes(*copied_video, output_directory, timestamps);
            const auto extraction_index = output_directory / "video_keyframes" / "index.json";
            ensure_private_dir(extraction_index.parent_path());
            write_json_file(extraction_index, extraction);
            manifest["media"]["videoKeyframes"] = make_relative(output_directory, extraction_index).generic_string();
            if (extraction.contains("warnings")) {
                for (const auto& warning : extraction["warnings"]) {
                    manifest["warnings"].push_back(warning);
                }
            }
        }

        manifest["actualDurationMs"] = actual_duration_ms;
        manifest["eventCount"] = event_count;
        manifest["actionCount"] = actions_json["actions"].size();
        manifest["frameCount"] = frames.size();
        manifest["keyframeCount"] = manifest["keyframes"].size();

        write_json_file(output_directory / "frames.json", frames_json);
        write_json_file(output_directory / "actions.json", actions_json);
        write_json_file(output_directory / "timeline.json", timeline);
        write_skill_file(
            output_directory / "SKILL.md",
            options.title,
            options.instruction_text,
            frames.size(),
            manifest["keyframes"].size(),
            event_count);
        // The manifest is the completion marker for readers.
        write_json_file(output_directory / "manifest.json", manifest);

        remove_file_if_exists(stop_file);

        return ok(
            "recorded teaching bundle " + path_to_utf8(output_directory) + " frames=" +
            std::to_string(frames.size()) + " keyframes=" + std::to_string(manifest["keyframes"].size()) +
            " actions=" + std::to_string(actions_json["actions"].size()));
    } catch (const std::exception& error) {
        return fail(error.what());
    }
}

}

OperationResult record_teaching_session(const RecordOptions& options) {
    if (options.frame_interval_ms == 0) {
        return fail("teach record frame-interval-ms must be greater than zero");
    }
    if (options.event_poll_ms == 0) {
        return fail("teach record event-poll-ms must be greater than zero");
    }
    if (options.video_keyframe_interval_ms == 0) {
        return fail("teach record video-keyframe-interval-ms must be greater than zero");
    }
    if (options.worker) {
        return run_recording_worker_session(options);
    }

    try {
        const auto state_file = options.state_file.empty() ? default_state_file() : options.state_file;
        auto active = read_active_recording(state_file);
        if (active.valid) {
            return stop_active_recording(active, options.stop_timeout_ms);
        }

        const auto output_directory = absolute_path(options.output_directory.empty() ? default_output_directory() : options.output_directory);
        const auto stop_file = options.stop_file.empty() ? default_stop_file(output_directory) : absolute_path(options.stop_file);
        if (!path_strictly_inside(stop_file, output_directory)) {
            return fail("teach record --stop-file must remain inside the recording output directory");
        }
        const auto log_file = default_log_file(output_directory);
        ensure_private_dir(output_directory);
        require_unused_output(output_directory);
        remove_file_if_exists(stop_file);

        const auto pid = spawn_recording_worker(options, output_directory, absolute_path(state_file), stop_file, log_file);
        write_active_recording_state(absolute_path(state_file), pid, output_directory, stop_file, log_file);
        std::this_thread::sleep_for(std::chrono::milliseconds{150});
        if (!process_alive(pid)) {
            remove_file_if_exists(state_file);
            return fail("teach recording worker exited immediately; log=" + path_to_utf8(log_file));
        }
        return ok(
            "started teaching recording output=" + path_to_utf8(output_directory) + " pid=" + std::to_string(pid) +
            "; run `kiseki teach record` again to stop");
    } catch (const std::exception& error) {
        return fail(error.what());
    }
}

OperationResult add_text_annotation(const AnnotateOptions& options) {
    if (options.session_directory.empty()) {
        return fail("teach annotate requires --session");
    }
    if (!options.has_frame_index && !options.has_event_index) {
        return fail("teach annotate requires --frame-index or --event-index");
    }
    if (options.text.empty()) {
        return fail("teach annotate requires --text or --file");
    }

    try {
        const auto& root = options.session_directory;
        auto manifest = nlohmann::json::object();
        const auto manifest_path = bundle_file(root, "manifest.json");
        if (std::filesystem::exists(manifest_path))
            manifest = nlohmann::json::parse(std::ifstream{manifest_path});

        if (options.has_frame_index) {
            const auto frames = nlohmann::json::parse(std::ifstream{bundle_file(root, manifest.value("framesFile", "frames.json"))});
            const auto& items = frames.at("frames").get_ref<const nlohmann::json::array_t&>();
            if (options.frame_index < 0 || std::none_of(items.begin(), items.end(), [&](const auto& frame) {
                    return frame.contains("index") && frame.at("index") == options.frame_index;
                }))
                return fail("unknown frame index");
        }
        if (options.has_event_index) {
            std::ifstream input{bundle_file(root, manifest.value("eventsFile", "events.jsonl"))};
            bool found = false;
            for (std::string line; std::getline(input, line);) {
                if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
                const auto event = nlohmann::json::parse(line);
                if (event.contains("index") && event.at("index") == options.event_index) {
                    found = true;
                    break;
                }
            }
            if (options.event_index < 0 || !found) return fail("unknown event index");
        }
        const auto path = bundle_file(root, manifest.value("annotationsFile", "annotations.json"));
        auto annotations = read_annotations(path);
        nlohmann::json item{
            {"id", "annotation-" + std::to_string(annotations.at("annotations").size() + 1)},
            {"createdAtUtc", utc_stamp()},
            {"text", options.text},
        };
        if (options.has_frame_index) {
            item["frameIndex"] = options.frame_index;
        }
        if (options.has_event_index) {
            item["eventIndex"] = options.event_index;
        }
        annotations["annotations"].push_back(std::move(item));
        write_json_file(path, annotations);
        return ok("annotation saved " + path.string());
    } catch (const std::exception& error) {
        return fail(error.what());
    }
}

OperationResult transcribe_audio(const TranscribeOptions& options) {
    if (options.audio_file.empty()) {
        return fail("teach transcribe requires --audio-file");
    }
    if (options.output_path.empty()) {
        return fail("teach transcribe requires --output");
    }
    if (options.model_path.empty()) {
        return fail("teach transcribe requires --model");
    }
    if (options.model_id.empty()) {
        return fail("teach transcribe requires --model-id");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(options.audio_file, ec)) {
        return fail("audio file does not exist or is not a regular file: " + path_to_utf8(options.audio_file));
    }

    const auto resolved_script = options.script_path.empty() ? default_transcribe_script_path() : options.script_path;
    if (resolved_script.empty() || !std::filesystem::is_regular_file(resolved_script, ec)) {
        return fail(
            "transcribe helper was not found next to the Kiseki installation; pass --script explicitly if using a custom helper");
    }

    if (!options.output_path.parent_path().empty()) {
        std::filesystem::create_directories(options.output_path.parent_path());
    }
    std::vector<std::string> args{
        path_to_utf8(resolved_script),
        "--model",
        path_to_utf8(options.model_path),
        "--model-id",
        options.model_id,
        "--download-if-missing",
        "--audio",
        path_to_utf8(options.audio_file),
        "--output",
        path_to_utf8(options.output_path),
    };
    if (!options.language.empty()) {
        args.push_back("--language");
        args.push_back(options.language);
    }
    if (!options.device.empty()) {
        args.push_back("--device");
        args.push_back(options.device);
    }
    if (!options.compute_type.empty()) {
        args.push_back("--compute-type");
        args.push_back(options.compute_type);
    }

    const int code = run_tool_process(default_python().string(), args);
    if (code != 0) {
        return fail("faster-whisper transcription failed with exit code " + std::to_string(code));
    }
    restrict_file_mode(options.output_path);
    return ok("transcribed audio to " + path_to_utf8(options.output_path));
}

}
