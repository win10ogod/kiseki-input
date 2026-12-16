#include "platform/session/cua_process.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <cwchar>
#include <stdexcept>
#include <vector>
#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace kiseki::platform::session::detail {
namespace {
struct TemporaryDirectory {
    std::filesystem::path path;
    TemporaryDirectory() {
#ifdef _WIN32
        static std::atomic<unsigned long long> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 64; ++attempt) {
            auto candidate = std::filesystem::temp_directory_path() /
                ("kiseki-cua-" + std::to_string(stamp) + "-" + std::to_string(counter++));
            std::error_code ec;
            if (std::filesystem::create_directory(candidate, ec) && !ec) {
                path = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("cannot allocate temporary directory for CUA process");
#else
        auto tmpl = (std::filesystem::temp_directory_path() / "kiseki-cua-XXXXXX").string();
        std::vector<char> buffer(tmpl.begin(), tmpl.end());
        buffer.push_back('\0');
        char* created = mkdtemp(buffer.data());
        if (created == nullptr) {
            throw std::runtime_error(std::string("cannot create private CUA temp directory: ") + std::strerror(errno));
        }
        path = created;
#endif
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

std::string read_file(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

#ifdef _WIN32
std::wstring wide(const std::string& text) {
    if (text.find('\0') != std::string::npos) {
        throw std::runtime_error("process argument must not contain embedded NUL bytes");
    }
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size == 0 && !text.empty()) throw std::runtime_error("invalid UTF-8 process argument");
    std::wstring result(size, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

std::wstring quote_argument(const std::string& argument) {
    std::wstring result = L"\"";
    unsigned slashes = 0;
    for (const auto c : wide(argument)) {
        if (c == L'\\') { ++slashes; continue; }
        result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        result += c;
    }
    result.append(slashes * 2, L'\\');
    return result + L'"';
}

bool has_path_separator(const std::wstring& value) {
    return value.find(L'\\') != std::wstring::npos || value.find(L'/') != std::wstring::npos;
}

// The inherited environment with the overrides applied, as a sorted CREATE_UNICODE_ENVIRONMENT block.
std::wstring environment_block(const EnvironmentOverrides& overrides) {
    std::vector<std::wstring> entries;
    if (auto* block = GetEnvironmentStringsW()) {
        for (auto* entry = block; *entry; entry += std::wcslen(entry) + 1) entries.emplace_back(entry);
        FreeEnvironmentStringsW(block);
    }
    // Names are case-insensitive; per-drive entries such as "=C:=C:\\" keep their leading '='.
    const auto name_of = [](const std::wstring& entry) { return entry.substr(0, entry.find(L'=', 1)); };
    const auto compare = [](const std::wstring& left, const std::wstring& right) {
        return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(), static_cast<int>(right.size()), TRUE);
    };
    for (const auto& [name, value] : overrides) {
        const auto key = wide(name);
        std::erase_if(entries, [&](const std::wstring& entry) { return compare(name_of(entry), key) == CSTR_EQUAL; });
        entries.push_back(key + L"=" + wide(value));
    }
    std::sort(entries.begin(), entries.end(), [&](const std::wstring& left, const std::wstring& right) {
        return compare(name_of(left), name_of(right)) == CSTR_LESS_THAN;
    });
    std::wstring result;
    for (const auto& entry : entries) { result += entry; result.push_back(L'\0'); }
    result.push_back(L'\0');
    return result;
}
#else
std::vector<std::string> environment_entries(const EnvironmentOverrides& overrides) {
    std::vector<std::string> entries;
    for (char** entry = environ; entry && *entry; ++entry) {
        const std::string text{*entry};
        const auto name = text.substr(0, text.find('='));
        if (std::none_of(overrides.begin(), overrides.end(), [&](const auto& item) { return item.first == name; })) entries.push_back(text);
    }
    for (const auto& [name, value] : overrides) entries.push_back(name + "=" + value);
    return entries;
}
#endif

ProcessResult launch(const std::vector<std::string>& args, const std::filesystem::path& input,
    const std::filesystem::path& output, const std::filesystem::path& error, bool wait, const EnvironmentOverrides& environment = {}, bool stdio = false) {
    if (args.empty()) return {2, "", "empty process command"};
    for (const auto& arg : args) {
        if (arg.find('\0') != std::string::npos) {
            return {2, "", "process argument must not contain embedded NUL bytes"};
        }
    }
#ifdef _WIN32
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const auto inherited_stream = [](DWORD stream) {
        const auto source = GetStdHandle(stream);
        HANDLE copy = INVALID_HANDLE_VALUE;
        if (source && source != INVALID_HANDLE_VALUE &&
            DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS))
            return copy;
        // GUI launches can lack a console stream. Do not redirect a valid pipe to NUL.
        if (source && source != INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        return CreateFileW(L"NUL", stream == STD_INPUT_HANDLE ? GENERIC_READ : GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    const HANDLE in = stdio ? inherited_stream(STD_INPUT_HANDLE) : CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const HANDLE out = stdio ? inherited_stream(STD_OUTPUT_HANDLE) : CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    const HANDLE err = stdio ? inherited_stream(STD_ERROR_HANDLE) : CreateFileW(error.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (in == INVALID_HANDLE_VALUE || out == INVALID_HANDLE_VALUE || err == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        for (const auto handle : {in, out, err}) if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        return {2, "", "cannot open CUA process streams: " + std::to_string(code)};
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = in;
    startup.StartupInfo.hStdOutput = out;
    startup.StartupInfo.hStdError = err;

    HANDLE inherit_handles[3] = {in, out, err};
    SIZE_T attr_list_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_list_size);
    std::vector<char> attr_buffer(attr_list_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buffer.data());
    bool has_attr_list = false;
    if (attr_list_size > 0 && InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_list_size) != FALSE) {
        if (UpdateProcThreadAttribute(
                attr_list,
                0,
                PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherit_handles,
                sizeof(inherit_handles),
                nullptr,
                nullptr) != FALSE) {
            startup.lpAttributeList = attr_list;
            has_attr_list = true;
        } else {
            DeleteProcThreadAttributeList(attr_list);
        }
    }

    if (stdio && !has_attr_list) {
        for (const auto handle : {in, out, err}) CloseHandle(handle);
        return {2, "", "cannot restrict inherited Driver stream handles"};
    }
    const std::wstring app_wide = wide(args.front());
    const wchar_t* app_name = has_path_separator(app_wide) ? app_wide.c_str() : nullptr;
    std::wstring command;
    for (const auto& arg : args) { if (!command.empty()) command += L' '; command += quote_argument(arg); }
    PROCESS_INFORMATION process{};
    auto block = environment.empty() ? std::wstring{} : environment_block(environment);
    DWORD creation_flags = (stdio ? 0 : CREATE_NO_WINDOW) | (has_attr_list ? EXTENDED_STARTUPINFO_PRESENT : 0) |
                           (block.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT);
    if (!wait) {
        creation_flags |= CREATE_NEW_PROCESS_GROUP;
    }
    const bool launched = CreateProcessW(
        app_name,
        command.data(),
        nullptr,
        nullptr,
        TRUE,
        creation_flags,
        block.empty() ? nullptr : block.data(),
        nullptr,
        &startup.StartupInfo,
        &process) != FALSE;
    const auto launch_error = GetLastError();
    if (has_attr_list) {
        DeleteProcThreadAttributeList(attr_list);
    }
    for (const auto handle : {in, out, err}) CloseHandle(handle);
    if (!launched) return {2, "", "cannot launch " + args.front() + ": Windows error " + std::to_string(launch_error)};
    CloseHandle(process.hThread);
    DWORD code = 0;
    if (wait) {
        if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_FAILED || !GetExitCodeProcess(process.hProcess, &code)) code = 2;
    }
    CloseHandle(process.hProcess);
    return {static_cast<int>(code), "", ""};
#else
    std::vector<char*> argv;
    for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    if (!wait) {
        // Double-fork detached daemon so it cannot leave zombie children or inherit terminal signals.
        int err_pipe[2]{-1, -1};
        if (pipe(err_pipe) != 0) {
            return {2, "", std::string("cannot create pipe: ") + std::strerror(errno)};
        }
        fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);

        const std::string in_path = input.string();
        const std::string out_path = output.string();
        const std::string err_path = error.string();
        const bool absolute_exec = !args.front().empty() && args.front().front() == '/';

        const pid_t first = fork();
        if (first < 0) {
            const int saved = errno;
            close(err_pipe[0]);
            close(err_pipe[1]);
            return {2, "", "cannot fork " + args.front() + ": " + std::strerror(saved)};
        }
        if (first == 0) {
            close(err_pipe[0]);
            if (setsid() < 0) {
                const int e = errno;
                static_cast<void>(write(err_pipe[1], &e, sizeof(e)));
                _exit(127);
            }
            const pid_t second = fork();
            if (second < 0) {
                const int e = errno;
                static_cast<void>(write(err_pipe[1], &e, sizeof(e)));
                _exit(127);
            }
            if (second > 0) {
                _exit(0);
            }
            const int in_fd = open(in_path.c_str(), O_RDONLY | O_NOFOLLOW);
            const int out_fd = open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
            const int err_fd = open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
            if (in_fd < 0 || out_fd < 0 || err_fd < 0) {
                const int e = errno ? errno : EIO;
                static_cast<void>(write(err_pipe[1], &e, sizeof(e)));
                _exit(127);
            }
            dup2(in_fd, STDIN_FILENO);
            dup2(out_fd, STDOUT_FILENO);
            dup2(err_fd, STDERR_FILENO);
            if (in_fd > STDERR_FILENO) close(in_fd);
            if (out_fd > STDERR_FILENO) close(out_fd);
            if (err_fd > STDERR_FILENO) close(err_fd);
            if (absolute_exec) {
                execv(argv[0], argv.data());
            } else {
                execvp(argv[0], argv.data());
            }
            const int e = errno;
            static_cast<void>(write(err_pipe[1], &e, sizeof(e)));
            _exit(127);
        }
        close(err_pipe[1]);
        int status = 0;
        while (waitpid(first, &status, 0) < 0 && errno == EINTR) {}
        int child_errno = 0;
        const ssize_t read_bytes = read(err_pipe[0], &child_errno, sizeof(child_errno));
        close(err_pipe[0]);
        if (read_bytes == static_cast<ssize_t>(sizeof(child_errno)) && child_errno != 0) {
            return {2, "", "cannot launch " + args.front() + ": " + std::strerror(child_errno)};
        }
        return {0, "", ""};
    }

    posix_spawn_file_actions_t actions;
    if (const int init_err = posix_spawn_file_actions_init(&actions); init_err != 0) {
        return {2, "", std::string("cannot initialize spawn actions: ") + std::strerror(init_err)};
    }
    int setup = stdio ? 0 : posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, input.c_str(), O_RDONLY | O_NOFOLLOW, 0600);
    if (!stdio && !setup) setup = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (!stdio && !setup) setup = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, error.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    pid_t pid = 0;
    const bool absolute_exec = !args.front().empty() && args.front().front() == '/';
    auto entries = environment.empty() ? std::vector<std::string>{} : environment_entries(environment);
    std::vector<char*> envp;
    for (auto& entry : entries) envp.push_back(entry.data());
    envp.push_back(nullptr);
    char* const* spawn_env = environment.empty() ? environ : envp.data();
    const int launched = setup
        ? setup
        : (absolute_exec
            ? posix_spawn(&pid, argv[0], &actions, nullptr, argv.data(), spawn_env)
            : posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), spawn_env));
    posix_spawn_file_actions_destroy(&actions);
    if (launched != 0) return {2, "", "cannot launch " + args.front() + ": " + std::strerror(launched)};
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return {2, "", "cannot wait for " + args.front() + ": " + std::strerror(errno)};
    }
    // A process ended by a signal reports 128 + signal, as shells do.
    return {WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 2, "", ""};
#endif
}
}

std::string path_text(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

std::string environment_text(const char* name) {
#ifdef _WIN32
    const auto key = wide(name);
    const auto length = GetEnvironmentVariableW(key.c_str(), nullptr, 0);
    if (length == 0) return {};
    std::wstring value(length, L'\0');
    const auto copied = GetEnvironmentVariableW(key.c_str(), value.data(), length);
    if (copied == 0 || copied >= length) return {};
    value.resize(copied);
    const auto size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
    return result;
#else
    const auto value = std::getenv(name);
    return value ? value : "";
#endif
}

ProcessResult run_stdio(const std::vector<std::string>& arguments) {
    try {
        return launch(arguments, {}, {}, {}, true, {}, true);
    } catch (const std::exception& error) { return {2, "", error.what()}; }
}

ProcessResult run_process(const std::vector<std::string>& arguments, const std::string& input, const EnvironmentOverrides& environment) {
    try {
        TemporaryDirectory temp;
        const auto stdin_path = temp.path / "stdin";
#ifndef _WIN32
        const int fd = open(stdin_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return {2, "", "cannot create CUA process input file"};
        std::size_t written_total = 0;
        while (written_total < input.size()) {
            const ssize_t n = write(fd, input.data() + written_total, input.size() - written_total);
            if (n < 0) {
                if (errno == EINTR) continue;
                close(fd);
                return {2, "", "cannot write CUA process input"};
            }
            written_total += static_cast<std::size_t>(n);
        }
        close(fd);
#else
        std::ofstream stream(stdin_path, std::ios::binary);
        stream << input;
        stream.close();
        if (!stream) return {2, "", "cannot write CUA process input"};
#endif
        auto result = launch(arguments, stdin_path, temp.path / "stdout", temp.path / "stderr", true, environment);
        result.output = read_file(temp.path / "stdout");
        result.error += read_file(temp.path / "stderr");
        return result;
    } catch (const std::exception& error) { return {2, "", error.what()}; }
}

ProcessResult start_process(const std::vector<std::string>& arguments, const std::filesystem::path& log) {
    try {
        std::filesystem::create_directories(log.parent_path());
#ifndef _WIN32
        std::error_code ec;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(log, ec))) {
            return {2, "", "refusing to write CUA daemon log through symlink"};
        }
#endif
        auto errors = log; errors += ".stderr";
#ifndef _WIN32
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(errors, ec))) {
            return {2, "", "refusing to write CUA daemon stderr log through symlink"};
        }
#endif
#ifdef _WIN32
        return launch(arguments, L"NUL", log, errors, false);
#else
        return launch(arguments, "/dev/null", log, errors, false);
#endif
    } catch (const std::exception& error) { return {2, "", error.what()}; }
}
}
