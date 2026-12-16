#include "core/config/config_validation.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>

namespace kiseki::core::config {

namespace {

bool one_of(std::string_view value, const auto& allowed) {
    return std::find(allowed.begin(), allowed.end(), value) != allowed.end();
}

bool contains_control_chars(std::string_view value) {
    return std::any_of(value.begin(), value.end(), [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20 || byte == 0x7f;
    });
}

bool contains_nul_or_newline(std::string_view value) {
    return std::any_of(value.begin(), value.end(), [](char c) {
        return c == '\0' || c == '\r' || c == '\n';
    });
}

bool is_unc_or_network_path(std::string_view value) {
    return value.starts_with("\\\\") || value.starts_with("//");
}

std::string lower_ascii(std::string_view value) {
    std::string out(value.size(), '\0');
    std::transform(value.begin(), value.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

void add_issue(ValidationResult& result, std::string path, std::string message) {
    result.issues.push_back(ValidationIssue{
        .path = std::move(path),
        .message = std::move(message),
    });
}

}

bool is_loopback_host(std::string_view host) {
    const std::string normalized = lower_ascii(host);
    return normalized == "127.0.0.1" || normalized == "::1" || normalized == "[::1]" || normalized == "localhost";
}

bool ValidationResult::valid() const {
    return issues.empty();
}

bool ValidationResult::has_issue(std::string_view path) const {
    return std::any_of(issues.begin(), issues.end(), [path](const ValidationIssue& issue) {
        return issue.path == path;
    });
}

ValidationResult validate_config(const AppConfig& config) {
    ValidationResult result;

    if (config.schema_version != 1) {
        add_issue(result, "schemaVersion", "schemaVersion must be 1");
    }

    if (config.webui.host.empty()) {
        add_issue(result, "webui.host", "host must not be empty");
    } else if (contains_control_chars(config.webui.host) || !is_loopback_host(config.webui.host)) {
        add_issue(
            result,
            "webui.host",
            "host must be a loopback address (127.0.0.1, ::1, or localhost); use CLI --host with --allow-non-loopback to expose non-loopback");
    }

    if (config.webui.port == 0) {
        add_issue(result, "webui.port", "port must be between 1 and 65535");
    }

    if (config.heartbeat.enabled && config.heartbeat.interval_seconds < 1) {
        add_issue(result, "heartbeat.intervalSeconds", "intervalSeconds must be at least 1 when heartbeat is enabled");
    }

    if (config.heartbeat.notification_enabled && config.heartbeat.message.empty()) {
        add_issue(result, "heartbeat.message", "message must not be empty when notifications are enabled");
    } else if (contains_control_chars(config.heartbeat.message)) {
        add_issue(result, "heartbeat.message", "message must not contain control characters");
    }

    constexpr std::array<std::string_view, 2> input_backends{
        "driver",
        "background-window",
    };
    if (!one_of(config.input.default_backend, input_backends)) {
        add_issue(result, "input.defaultBackend", "defaultBackend must be driver or background-window");
    }

    constexpr std::array<std::string_view, 7> windows_drivers{
        "AnyDriver",
        "SendInput",
        "Logitech",
        "LogitechGHubNew",
        "Razer",
        "DD",
        "MouClassInputInjection",
    };
    if (!one_of(config.input.windows_driver, windows_drivers)) {
        add_issue(
            result,
            "input.windowsDriver",
            "windowsDriver must be AnyDriver, SendInput, Logitech, LogitechGHubNew, Razer, DD, or MouClassInputInjection");
    }

    if (!config.input.windows_driver_argument.empty()) {
        if (config.input.windows_driver == "MouClassInputInjection") {
            const auto &argument = config.input.windows_driver_argument;
            const bool digits = std::all_of(argument.begin(), argument.end(),
                                            [](unsigned char c) { return c >= '0' && c <= '9'; });
            const auto pid = digits && argument.size() <= 10 ? std::stoull(argument) : 0;
            if (!pid || pid > std::numeric_limits<std::uint32_t>::max()) {
                add_issue(result, "input.windowsDriverArgument",
                          "windowsDriverArgument must be a nonzero process id for MouClassInputInjection");
            }
        } else if (config.input.windows_driver != "DD") {
            add_issue(result, "input.windowsDriverArgument",
                      "windowsDriverArgument applies only to DD (DLL path) or MouClassInputInjection (process id)");
        }
    }

    if (config.input.linux_driver != "uinput") {
        add_issue(result, "input.linuxDriver", "linuxDriver must be uinput");
    }

    if (contains_nul_or_newline(config.screenshot.default_output_directory) ||
        is_unc_or_network_path(config.screenshot.default_output_directory)) {
        add_issue(
            result,
            "screenshot.defaultOutputDirectory",
            "defaultOutputDirectory must be a local path without control characters or UNC/network prefixes");
    }

    if (config.screenshot.burst_fps < 1 || config.screenshot.burst_fps > 240) {
        add_issue(result, "screenshot.burstFps", "burstFps must be between 1 and 240");
    }

    if (config.screenshot.burst_frames < 1 || config.screenshot.burst_frames > 240) {
        add_issue(result, "screenshot.burstFrames", "burstFrames must be between 1 and 240");
    }

    constexpr std::array<std::string_view, 1> formats{"bmp"};
    if (!one_of(config.screenshot.format, formats)) {
        add_issue(result, "screenshot.format", "format must be bmp");
    }

    return result;
}

}
