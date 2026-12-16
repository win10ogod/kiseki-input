#include "core/config/config_store.hpp"

#include "core/atomic_file.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

#include "core/config/config_validation.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace kiseki::core::config {

namespace {

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

std::filesystem::path utf8_to_path(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

std::optional<std::string> getenv_string(const char* name) {
#ifdef _WIN32
    const int wide_len = MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
    if (wide_len <= 0) {
        return std::nullopt;
    }
    std::wstring wide_name(static_cast<std::size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wide_name.data(), wide_len);
    const DWORD size = GetEnvironmentVariableW(wide_name.c_str(), nullptr, 0);
    if (size == 0) {
        return std::nullopt;
    }
    std::wstring value(static_cast<std::size_t>(size), L'\0');
    const DWORD copied = GetEnvironmentVariableW(wide_name.c_str(), value.data(), size);
    if (copied == 0 || copied >= size) {
        return std::nullopt;
    }
    value.resize(copied);
    const int utf8_len =
        WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) {
        return std::nullopt;
    }
    std::string utf8(static_cast<std::size_t>(utf8_len), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), utf8.data(), utf8_len, nullptr, nullptr);
    if (utf8.empty()) {
        return std::nullopt;
    }
    return utf8;
#else
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        return std::nullopt;
    }
    return std::string{value};
#endif
}

#ifndef _WIN32
std::optional<std::string> passwd_home() {
    struct passwd pwd {};
    struct passwd* result = nullptr;
    long buf_size = sysconf(_SC_GETPW_R_SIZE_MAX);
    if (buf_size <= 0 || buf_size > 16384) {
        buf_size = 4096;
    }
    std::string buffer(static_cast<std::size_t>(buf_size), '\0');
    if (getpwuid_r(getuid(), &pwd, buffer.data(), buffer.size(), &result) == 0 && result != nullptr &&
        result->pw_dir != nullptr && result->pw_dir[0] == '/') {
        return std::string{result->pw_dir};
    }
    return std::nullopt;
}
#endif

std::string validation_error(const ValidationResult& validation) {
    std::ostringstream stream;
    for (std::size_t index = 0; index < validation.issues.size(); ++index) {
        const auto& issue = validation.issues[index];
        if (index > 0) {
            stream << "; ";
        }
        stream << issue.path << ": " << issue.message;
    }
    return stream.str();
}

std::string file_error(std::string_view operation, const std::filesystem::path& path) {
    return std::string{operation} + ": " + path_to_utf8(path);
}

std::string file_error(
    std::string_view operation,
    const std::filesystem::path& path,
    const std::error_code& error_code) {
    return std::string{operation} + ": " + path_to_utf8(path) + ": " + error_code.message();
}

}

EnvironmentSnapshot current_environment() {
    auto home = getenv_string("HOME");
#ifndef _WIN32
    if (!home.has_value()) {
        home = passwd_home();
    }
#endif
    return EnvironmentSnapshot{
        .appdata = getenv_string("APPDATA"),
        .xdg_config_home = getenv_string("XDG_CONFIG_HOME"),
        .home = std::move(home),
    };
}

PlatformKind current_platform() {
#ifdef _WIN32
    return PlatformKind::Windows;
#elif defined(__APPLE__)
    return PlatformKind::MacOS;
#else
    return PlatformKind::Linux;
#endif
}

std::filesystem::path default_config_path(const EnvironmentSnapshot& env, PlatformKind platform) {
    if (platform == PlatformKind::Windows) {
        if (!env.appdata.has_value() || env.appdata->empty()) {
            return {};
        }
        return utf8_to_path(*env.appdata) / "KisekiInput" / "config.json";
    }

    if (platform == PlatformKind::MacOS) {
        if (!env.home.has_value() || env.home->empty() || env.home->front() != '/') {
            return {};
        }
        return utf8_to_path(*env.home) / "Library" / "Application Support" / "KisekiInput" / "config.json";
    }

    // Per the XDG Base Directory Specification, ignore non-absolute XDG_CONFIG_HOME.
    if (env.xdg_config_home.has_value() && !env.xdg_config_home->empty() && env.xdg_config_home->front() == '/') {
        return utf8_to_path(*env.xdg_config_home) / "kiseki-input" / "config.json";
    }

    if (!env.home.has_value() || env.home->empty() || env.home->front() != '/') {
        return {};
    }
    return utf8_to_path(*env.home) / ".config" / "kiseki-input" / "config.json";
}

ConfigStore::ConfigStore(std::filesystem::path path)
    : path_{std::move(path)} {}

const std::filesystem::path& ConfigStore::path() const {
    return path_;
}

StoreResult ConfigStore::load_or_default() const {
    if (path_.empty()) {
        return StoreResult{
            .ok = false,
            .config = default_config(),
            .error = "config path could not be resolved from user environment; pass --config explicitly",
        };
    }

    std::error_code error_code;
    const auto status = std::filesystem::status(path_, error_code);
    if (error_code) {
        if (error_code == std::errc::no_such_file_or_directory) {
            return StoreResult{
                .ok = true,
                .config = default_config(),
                .error = "",
            };
        }
        return StoreResult{
            .ok = false,
            .config = default_config(),
            .error = file_error("failed to inspect config file", path_, error_code),
        };
    }
    if (!std::filesystem::exists(status)) {
        return StoreResult{
            .ok = true,
            .config = default_config(),
            .error = "",
        };
    }
    if (!std::filesystem::is_regular_file(status)) {
        return StoreResult{
            .ok = false,
            .config = default_config(),
            .error = file_error("config path is not a regular file", path_),
        };
    }

    std::ifstream file{path_, std::ios::binary};
    if (!file) {
        return StoreResult{
            .ok = false,
            .config = default_config(),
            .error = file_error("failed to open config file", path_),
        };
    }

    try {
        nlohmann::json json;
        file >> json;
        AppConfig config = config_from_json(json);
        const ValidationResult validation = validate_config(config);
        if (!validation.valid()) {
            return StoreResult{
                .ok = false,
                .config = config,
                .error = validation_error(validation),
            };
        }

        return StoreResult{
            .ok = true,
            .config = config,
            .error = "",
        };
    } catch (const std::exception& error) {
        return StoreResult{
            .ok = false,
            .config = default_config(),
            .error = file_error("failed to parse config file", path_) + ": " + error.what(),
        };
    }
}

SaveResult ConfigStore::save(const AppConfig& config) const {
    if (path_.empty()) {
        return SaveResult{
            .ok = false,
            .error = "config path could not be resolved from user environment; pass --config explicitly",
        };
    }

    const ValidationResult validation = validate_config(config);
    if (!validation.valid()) {
        return SaveResult{
            .ok = false,
            .error = validation_error(validation),
        };
    }

    std::error_code error_code;
    const auto parent = path_.parent_path();
    bool created_parent = false;
    if (!parent.empty()) {
        const bool existed = std::filesystem::exists(parent, error_code);
        error_code.clear();
        created_parent = std::filesystem::create_directories(parent, error_code) && !existed;
    }
    if (error_code) {
        return SaveResult{
            .ok = false,
            .error = file_error("failed to create config directory", parent, error_code),
        };
    }
#ifndef _WIN32
    if (created_parent) {
        std::filesystem::permissions(
            parent,
            std::filesystem::perms::owner_all,
            std::filesystem::perm_options::replace,
            error_code);
    }
#endif

    const std::string payload = to_json(config).dump(2) + "\n";
    std::string write_error;
    if (!write_file_atomically(path_, payload, write_error)) {
        return SaveResult{
            .ok = false,
            .error = std::move(write_error),
        };
    }

    return SaveResult{
        .ok = true,
        .error = "",
    };
}

}
