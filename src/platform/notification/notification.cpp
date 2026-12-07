#include "platform/notification/notification.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/config/config_store.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace kiseki::platform::notification {

namespace {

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

bool contains_control_chars(const std::string& value) {
    return std::any_of(value.begin(), value.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20 || byte == 0x7f;
    });
}

#ifdef _WIN32
std::wstring utf8_to_utf16(const std::string& text) {
    if (text.empty()) {
        return {};
    }

    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size == 0) {
        return {};
    }

    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}
#else
std::string find_absolute_executable(const std::string& name) {
    const char* raw_path = std::getenv("PATH");
    if (raw_path == nullptr) {
        return {};
    }
    std::istringstream stream{raw_path};
    std::string segment;
    while (std::getline(stream, segment, ':')) {
        if (segment.empty() || segment.front() != '/') {
            continue;
        }
        const auto candidate = std::filesystem::path{segment} / name;
        struct stat st {};
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && access(candidate.c_str(), X_OK) == 0) {
            return candidate.string();
        }
    }
    return {};
}

int spawn_and_wait(const std::string& binary, const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = 0;
    const int err = posix_spawn(&pid, binary.c_str(), nullptr, nullptr, argv.data(), environ);
    if (err != 0) {
        return -1;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

#ifndef __APPLE__
std::string escape_pango_markup(const std::string& text) {
    std::string escaped;
    escaped.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&': escaped += "&amp;"; break;
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        default: escaped.push_back(c); break;
        }
    }
    return escaped;
}
#endif
#endif

}

OperationResult notify_once(const std::string& message) {
    if (message.empty()) {
        return fail("notification message is empty");
    }
    if (contains_control_chars(message)) {
        return fail("notification message must not contain control characters");
    }

#ifdef _WIN32
    const std::wstring wide_message = utf8_to_utf16(message);
    if (wide_message.empty()) {
        return fail("failed to decode UTF-8 notification message");
    }
    const int button = MessageBoxW(
        nullptr,
        wide_message.c_str(),
        L"Kiseki Input",
        MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    if (button == 0) {
        return fail("Windows MessageBoxW failed");
    }
    return ok("notification shown");
#elif defined(__APPLE__)
    const int code = spawn_and_wait(
        "/usr/bin/osascript",
        {
            "/usr/bin/osascript",
            "-e",
            "on run argv",
            "-e",
            "display notification (item 1 of argv) with title \"Kiseki Input\"",
            "-e",
            "end run",
            "--",
            message,
        });
    if (code != 0) {
        return fail("macOS notification via osascript failed");
    }
    return ok("notification shown");
#else
    const std::string binary = find_absolute_executable("notify-send");
    if (binary.empty()) {
        return fail("notify-send was not found on PATH");
    }
    const std::string safe_body = escape_pango_markup(message);
    const int code = spawn_and_wait(binary, {binary, "--", "Kiseki Input", safe_body});
    if (code != 0) {
        return fail("notify-send failed");
    }
    return ok("notification shown");
#endif
}

int run_heartbeat_daemon(const std::filesystem::path& config_path, bool once, std::ostream& out, std::ostream& err) {
    const kiseki::core::config::ConfigStore store{config_path};

    while (true) {
        const auto loaded = store.load_or_default();
        if (!loaded.ok) {
            err << "config error: " << loaded.error << '\n';
            err.flush();
            return 2;
        }

        const auto& heartbeat = loaded.config.heartbeat;
        if (!heartbeat.enabled) {
            out << "heartbeat disabled\n";
            out.flush();
            return 0;
        }

        if (heartbeat.notification_enabled) {
            const auto result = notify_once(heartbeat.message);
            if (!result.ok) {
                err << result.error << '\n';
                err.flush();
                return result.code;
            }
            out << result.message << '\n';
            out.flush();
        } else {
            out << "heartbeat notification disabled\n";
            out.flush();
        }

        if (once) {
            return 0;
        }

        std::this_thread::sleep_for(std::chrono::seconds{heartbeat.interval_seconds});
    }
}

}
