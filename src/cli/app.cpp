#include "cli/app.hpp"
#include "cli/cua_commands.hpp"

#include <CLI/CLI.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/capabilities/capabilities_model.hpp"
#include "core/config/config_model.hpp"
#include "core/config/config_store.hpp"
#include "core/config/config_validation.hpp"
#include "core/version.hpp"
#include "platform/capture/image_writer.hpp"
#include "platform/capture/screenshot.hpp"
#include "platform/input/input.hpp"
#include "platform/input/sequence_support.hpp"
#include "platform/notification/notification.hpp"
#include "platform/observe/ui_observation.hpp"
#include "platform/permissions/permissions.hpp"
#include "platform/runtime_capabilities.hpp"
#include "platform/session/background_desktop.hpp"
#include "platform/session/macos_cua.hpp"
#include "platform/session/cua_runtime.hpp"
#include "platform/target/target.hpp"
#include "platform/teach/recording.hpp"
#include "webui/web_server.hpp"

namespace kiseki::cli {

namespace {

using kiseki::core::capabilities::foundation_capabilities;
using kiseki::core::capabilities::to_json;
using kiseki::core::config::ConfigStore;
using kiseki::core::config::current_environment;
using kiseki::core::config::current_platform;
using kiseki::core::config::default_config_path;

int show_config(const std::filesystem::path& config_path, Io io) {
    const ConfigStore store{config_path};
    const auto result = store.load_or_default();
    if (!result.ok) {
        io.err << result.error << '\n';
        return 2;
    }

    io.out << kiseki::core::config::to_json(result.config).dump(2) << '\n';
    return 0;
}

int validate_config_command(const std::filesystem::path& config_path, Io io) {
    const ConfigStore store{config_path};
    const auto result = store.load_or_default();
    if (!result.ok) {
        io.err << result.error << '\n';
        return 2;
    }

    io.out << "configuration is valid\n";
    return 0;
}

const char* availability(bool available) {
    return available ? "available" : "unavailable";
}

int print_operation_result(const kiseki::platform::OperationResult& result, Io io) {
    if (result.ok) {
        if (!result.message.empty()) {
            io.out << result.message << '\n';
        }
    }
    if (!result.error.empty()) {
        io.err << result.error << '\n';
    }
    return result.code;
}

int print_capture_result(const kiseki::platform::CaptureResult &result, Io io, bool json_output = false) {
    if (json_output) {
        nlohmann::json value{{"ok", result.ok},       {"output", result.output_path.string()},
                             {"width", result.width}, {"height", result.height},
                             {"error", result.error}, {"coordinates", nullptr}};
        if (const auto format = kiseki::platform::capture::image_format_for_path(result.output_path))
            value["format"] = kiseki::platform::capture::image_format_name(*format);
        if (result.coordinates) {
            const auto &c = *result.coordinates;
            value["coordinates"] = {
                {"space", c.space},
                {"originX", c.origin_x},
                {"originY", c.origin_y},
                {"width", c.width},
                {"height", c.height},
                {"pixelsPerUnitX", c.pixels_per_unit_x},
                {"pixelsPerUnitY", c.pixels_per_unit_y},
                {"pixelToScreen",
                 "screenX = originX + pixelX / pixelsPerUnitX; screenY = originY + pixelY / pixelsPerUnitY"},
                {"imageOrigin", "top-left"},
                {"bounds", c.window_id ? "full-window" : "desktop"}};
            if (c.window_id)
                value["coordinates"]["windowId"] = *c.window_id;
            if (!c.bounds_source.empty())
                value["coordinates"]["boundsSource"] = c.bounds_source;
            if (c.client_area)
                value["coordinates"]["clientArea"] = {{"x", c.client_area->x},
                                                      {"y", c.client_area->y},
                                                      {"width", c.client_area->width},
                                                      {"height", c.client_area->height},
                                                      {"units", "image-pixels"}};
        }
        io.out << value.dump(2) << '\n';
        return result.code;
    }
    if (result.ok) {
        io.out << "captured " << result.output_path.string() << " " << result.width << "x" << result.height << '\n';
    } else {
        io.err << result.error << '\n';
    }
    return result.code;
}

constexpr const char* kCurrentPlatform =
#ifdef _WIN32
    "windows";
#elif defined(__APPLE__)
    "macos";
#else
    "linux";
#endif

// Static platform support for each mode; runtime readiness (DISPLAY, permissions,
// installed providers) is reported by `kiseki capabilities`.
void add_mode_availability(nlohmann::json& mode, std::initializer_list<const char*> platforms, const char* note_here = nullptr) {
    bool available = false;
    nlohmann::json names = nlohmann::json::array();
    for (const char* platform : platforms) {
        names.push_back(platform);
        available = available || std::string_view{platform} == kCurrentPlatform;
    }
    mode["platforms"] = std::move(names);
    mode["availableOnCurrentPlatform"] = available;
    if (note_here != nullptr) {
        mode["currentPlatformNote"] = note_here;
    }
}

nlohmann::json operation_modes_json();

nlohmann::json operation_modes_json_with_availability() {
    auto modes = operation_modes_json();
    modes["currentPlatform"] = kCurrentPlatform;
    for (auto& mode : modes["modeMatrix"]) {
        const auto id = mode.at("id").get<std::string>();
        if (id == "current-session") {
            add_mode_availability(mode, {"windows", "macos", "linux"},
                                  std::string_view{kCurrentPlatform} == "linux" ? "Linux input requires an X11 session; Wayland supports portal screenshots only." : nullptr);
        } else if (id == "selected-window-background") {
            add_mode_availability(mode, {"windows", "linux"},
                                  std::string_view{kCurrentPlatform} == "macos" ? "macOS supports background window screenshot only; use background cua for target-routed input." : nullptr);
        } else if (id == "linux-isolated-display") {
            add_mode_availability(mode, {"linux"});
        } else if (id == "cua-target-routed") {
            add_mode_availability(mode, {"windows", "macos", "linux"}, "Requires an installed Cua Driver; check background cua status.");
        }
    }
    return modes;
}

nlohmann::json operation_modes_json() {
    return nlohmann::json{
        {"schemaVersion", 1},
        {"strictRules", nlohmann::json::array({
            "Commands starting with input are current-session operations and may use the real pointer or active focus.",
            "Commands starting with screenshot are current-session or target-window captures, not background operation verification.",
            "Commands starting with background are background, isolated-session, or target-routed commands.",
            "Verify a background action with a screenshot from the same background family, not with screenshot desktop.",
            "Use observe ui before screenshot-based verification when structured UI data can answer the task.",
            "modeMatrix availableOnCurrentPlatform is static platform support; kiseki capabilities reports runtime readiness.",
        })},
        {"operationFamilies", {
            {"nonBackground", nlohmann::json::array({
                "kiseki input key|combo|text|mouse|drag",
            })},
            {"background", nlohmann::json::array({
                "kiseki background window text|key|mouse|drag",
                "kiseki background desktop launch|text|key|mouse",
                "kiseki background cua launch|click|text|key|hotkey|drag|draw",
            })},
            {"notOperational", nlohmann::json::array({
                "kiseki observe ui",
                "kiseki target list|inspect",
                "kiseki background cua feedback",
            })},
        }},
        {"screenshotFamilies", {
            {"nonBackground", nlohmann::json::array({
                "kiseki screenshot desktop",
                "kiseki screenshot burst",
                "kiseki screenshot window",
                "kiseki screenshot window-burst",
            })},
            {"background", nlohmann::json::array({
                "kiseki background window screenshot",
                "kiseki background desktop screenshot",
                "kiseki background cua screenshot",
                "kiseki background cua state --output",
            })},
            {"notScreenshot", nlohmann::json::array({
                "kiseki observe ui",
                "kiseki background cua state without --output",
            })},
        }},
        {"modeMatrix", nlohmann::json::array({
            {
                {"id", "current-session"},
                {"background", false},
                {"capturesScreenOrTarget", true},
                {"canMoveRealPointer", true},
                {"dependsOnFocus", true},
                {"commands", nlohmann::json::array({
                    "kiseki input ...",
                    "kiseki screenshot desktop|burst|window|window-burst ...",
                })},
                {"coordinateSpace", "screen or virtual-screen coordinates"},
                {"verifyWith", "kiseki screenshot desktop or kiseki screenshot window"},
            },
            {
                {"id", "selected-window-background"},
                {"background", true},
                {"capturesScreenOrTarget", true},
                {"canMoveRealPointer", false},
                {"dependsOnFocus", false},
                {"commands", nlohmann::json::array({
                    "kiseki background window screenshot ...",
                    "kiseki background window text|key|mouse|drag ...",
                })},
                {"coordinateSpace", "target client-area coordinates"},
                {"verifyWith", "kiseki background window screenshot"},
                {"limits", "Input works only when the target accepts platform window messages or public automation events."},
            },
            {
                {"id", "linux-isolated-display"},
                {"background", true},
                {"capturesScreenOrTarget", true},
                {"canMoveRealPointer", false},
                {"dependsOnFocus", false},
                {"commands", nlohmann::json::array({
                    "kiseki background desktop start|status|launch|screenshot|text|key|mouse|stop ...",
                })},
                {"coordinateSpace", "isolated Xvfb display coordinates"},
                {"verifyWith", "kiseki background desktop screenshot"},
            },
            {
                {"id", "cua-target-routed"},
                {"background", true},
                {"capturesScreenOrTarget", true},
                {"canMoveRealPointer", false},
                {"dependsOnFocus", false},
                {"commands", nlohmann::json::array({
                    "kiseki background cua status|launch|windows|state|screenshot|click|text|key|hotkey|drag|draw ...",
                })},
                {"coordinateSpace", "window-local screenshot coordinates when --window-id is used"},
                {"verifyWith", "kiseki background cua screenshot or kiseki background cua state --output"},
                {"catalog", "kiseki background cua catalog"},
                {"driverReference", cua::reference_version},
                {"limits", "Target-routed defaults only. Explicit foreground, desktop and raw Driver calls follow the provider's scope and may use the real pointer."},
            },
        })},
    };
}

void print_operation_modes(Io io) {
    io.out << "Kiseki operation mode guide\n";
    io.out << "Strict split:\n";
    io.out << "  Non-background operations: kiseki input key|combo|text|mouse|drag\n";
    io.out << "  Non-background screenshots: kiseki screenshot desktop|burst|window|window-burst\n";
    io.out << "  Background screenshots: kiseki background window screenshot; kiseki background desktop screenshot; kiseki background cua screenshot/state --output\n";
    io.out << "  Background operations: kiseki background window text|key|mouse|drag; kiseki background desktop launch|text|key|mouse; kiseki background cua launch|click|text|key|hotkey|drag|draw\n";
    io.out << "Stable selection rules:\n";
    io.out << "  1. Use kiseki observe ui before screenshots when structured UI data is enough.\n";
    io.out << "  2. Use kiseki input ... only for current-session work where focus/pointer use is acceptable.\n";
    io.out << "  3. Use kiseki background window screenshot for non-activating selected-window verification.\n";
    io.out << "  4. Use kiseki background desktop screenshot to verify Linux Xvfb background desktop actions.\n";
    io.out << "  5. Use kiseki background cua screenshot or state --output to verify CUA target-routed actions.\n";
    io.out << "  6. Do not verify background actions with kiseki screenshot desktop; it captures the current visible desktop.\n";
    io.out << "Coordinate spaces:\n";
    io.out << "  input ...: screen or virtual-screen coordinates\n";
    io.out << "  background window ...: target client-area coordinates\n";
    io.out << "  background desktop ...: isolated DISPLAY coordinates\n";
    io.out << "  background cua ...: window-local screenshot coordinates when --window-id is used\n";
    io.out << "Platform support on " << kCurrentPlatform << " (runtime readiness: kiseki capabilities):\n";
    const auto modes = operation_modes_json_with_availability();
    for (const auto& mode : modes.at("modeMatrix")) {
        io.out << "  " << mode.at("id").get<std::string>() << ": "
               << (mode.at("availableOnCurrentPlatform").get<bool>() ? "supported" : "not supported");
        if (mode.contains("currentPlatformNote")) {
            io.out << " (" << mode.at("currentPlatformNote").get<std::string>() << ")";
        }
        io.out << '\n';
    }
}

// numericId is the same window id in decimal, as CUA and other providers print it.
nlohmann::json numeric_window_id_json(const std::string& id) {
    const auto value = kiseki::platform::target::window_id_value(id);
    return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

nlohmann::json target_window_to_json(const kiseki::platform::target::TargetWindow& window) {
    return nlohmann::json{
        {"id", window.id},
        {"numericId", numeric_window_id_json(window.id)},
        {"title", window.title},
        {"pid", window.pid},
        {"pidSource", window.pid_source},
        {"x", window.x},
        {"y", window.y},
        {"width", window.width},
        {"height", window.height},
    };
}

nlohmann::json target_child_window_to_json(const kiseki::platform::target::TargetChildWindow& window) {
    return nlohmann::json{
        {"id", window.id},
        {"numericId", numeric_window_id_json(window.id)},
        {"parentId", window.parent_id},
        {"title", window.title},
        {"className", window.class_name},
        {"x", window.x},
        {"y", window.y},
        {"width", window.width},
        {"height", window.height},
    };
}

int print_target_list_result(const kiseki::platform::target::ListResult& result, Io io) {
    if (!result.ok) {
        io.err << result.error << '\n';
        return result.code;
    }

    nlohmann::json targets = nlohmann::json::array();
    for (const auto& window : result.windows) {
        targets.push_back(target_window_to_json(window));
    }
    io.out << nlohmann::json{{"targets", std::move(targets)}}.dump(
                  2, ' ', false, nlohmann::json::error_handler_t::replace)
           << '\n';
    return 0;
}

int print_target_inspect_result(const kiseki::platform::target::InspectResult& result, Io io) {
    if (!result.ok) {
        io.err << result.error << '\n';
        return result.code;
    }

    nlohmann::json children = nlohmann::json::array();
    for (const auto& child : result.children) {
        children.push_back(target_child_window_to_json(child));
    }
    io.out << nlohmann::json{
                  {"target", target_window_to_json(result.window)},
                  {"children", std::move(children)},
              }
                  .dump(2, ' ', false, nlohmann::json::error_handler_t::replace)
           << '\n';
    return 0;
}

// Exit 0 when the permission is granted; 2 when it is missing or the check is unsupported.
int print_permission_status(const kiseki::platform::permissions::PermissionStatus& status, bool json_output, Io io) {
    const int code = status.supported && status.granted ? 0 : 2;
    if (json_output) {
        io.out << nlohmann::json{
            {"permission", status.permission},
            {"supported", status.supported},
            {"granted", status.granted},
            {"prompted", status.prompted},
            {"settingsOpened", status.settings_opened},
            {"message", status.message},
        }.dump(2) << '\n';
        return code;
    }
    if (status.supported) {
        io.out << status.message << '\n';
    } else {
        io.err << status.message << '\n';
    }
    return code;
}

// Exit 0 only when the Kiseki-started display is running and reachable.
int print_background_desktop_status(const kiseki::platform::session::BackgroundDesktopStatus& status, bool json_output, Io io) {
    const int code = status.state == "running" ? 0 : 2;
    if (json_output) {
        nlohmann::json value{
            {"display", status.display},
            {"state", status.state},
            {"running", status.state == "running"},
            {"supported", status.supported},
            {"message", status.message},
        };
        if (status.supported && status.state != "invalid-display") {
            value["pidFile"] = status.pid_file.string();
            value["pid"] = status.pid == 0 ? nlohmann::json(nullptr) : nlohmann::json(status.pid);
            value["processAlive"] = status.process_alive;
            value["processName"] = status.process_name.empty() ? nlohmann::json(nullptr) : nlohmann::json(status.process_name);
            value["displayReachable"] = status.display_reachable;
            value["screen"] = status.display_reachable
                ? nlohmann::json{{"width", status.width}, {"height", status.height}, {"depth", status.depth}}
                : nlohmann::json(nullptr);
        }
        io.out << value.dump(2) << '\n';
        return code;
    }
    if (!status.supported || status.state == "invalid-display") {
        io.err << status.message << '\n';
        return code;
    }
    io.out << "background desktop " << status.display << ": " << status.state << '\n';
    io.out << "  " << status.message << '\n';
    if (status.display_reachable) {
        io.out << "  screen: " << status.width << "x" << status.height << "x" << status.depth << '\n';
    }
    io.out << "  pid file: " << status.pid_file.string() << '\n';
    return code;
}

int print_observe_ui_result(const kiseki::platform::observe::UiObservationResult& result, Io io) {
    if (!result.ok) {
        io.err << result.error << '\n';
        return result.code;
    }

    nlohmann::json elements = nlohmann::json::array();
    for (const auto& element : result.elements) {
        nlohmann::json item{
            {"kind", element.kind},
            {"id", element.id},
            {"parentId", element.parent_id},
            {"depth", element.depth},
        };
        if (!element.name.empty()) item["name"] = element.name;
        if (!element.title.empty()) item["title"] = element.title;
        if (!element.automation_id.empty()) item["automationId"] = element.automation_id;
        if (!element.class_name.empty()) item["className"] = element.class_name;
        if (!element.localized_control_type.empty()) item["localizedControlType"] = element.localized_control_type;
        if (!element.framework_id.empty()) item["frameworkId"] = element.framework_id;
        if (!element.role.empty()) item["role"] = element.role;
        if (!element.subrole.empty()) item["subrole"] = element.subrole;
        if (!element.description.empty()) item["description"] = element.description;
        if (!element.value.empty()) item["value"] = element.value;
        if (element.control_type != 0) item["controlType"] = element.control_type;
        if (element.process_id != 0) item["processId"] = element.process_id;
        if (element.has_enabled) item["enabled"] = element.enabled;
        if (element.has_offscreen) item["offscreen"] = element.offscreen;
        if (element.has_bounds) {
            item["bounds"] = {
                {"x", element.x},
                {"y", element.y},
                {"width", element.width},
                {"height", element.height},
            };
        }
        elements.push_back(std::move(item));
    }

    nlohmann::json output{
        {"source", result.source.empty() ? "platform-window-tree" : result.source},
        {"visual", result.visual},
        {"coordinateSpace", result.coordinate_space},
        {"truncated", result.truncated},
        {"target", target_window_to_json(result.target)},
        {"elements", std::move(elements)},
    };
    if (!result.fallback_reason.empty()) {
        output["fallbackReason"] = result.fallback_reason;
    }
    io.out << output.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    return 0;
}

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

std::string read_text_file(const std::filesystem::path& path) {
    constexpr std::uintmax_t kMaxTextFileBytes = 16ULL * 1024ULL * 1024ULL;
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (ec || status.type() == std::filesystem::file_type::not_found) {
        throw std::runtime_error{"failed to open text file: " + path_to_utf8(path)};
    }
    if (!std::filesystem::is_regular_file(status)) {
        throw std::runtime_error{"failed to open text file (not a regular file): " + path_to_utf8(path)};
    }
    const auto file_size = std::filesystem::file_size(path, ec);
    if (ec || file_size > kMaxTextFileBytes) {
        throw std::runtime_error{"text file exceeds maximum supported size: " + path_to_utf8(path)};
    }
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        throw std::runtime_error{"failed to open text file: " + path_to_utf8(path)};
    }
    std::ostringstream stream;
    stream << file.rdbuf();
    if (file.bad()) {
        throw std::runtime_error{"failed to read text file: " + path_to_utf8(path)};
    }
    return stream.str();
}

kiseki::platform::target::TargetQuery to_target_query(const TargetOptions& options) {
    return kiseki::platform::target::TargetQuery{
        .title = options.title,
        .pid = options.pid,
        .window_id = options.window_id,
    };
}

void add_target_options(CLI::App* command, TargetOptions& options) {
    command->add_option("--target-title", options.title, "Target window title substring");
    command->add_option("--target-pid", options.pid, "Target process id");
    command->add_option("--target-window-id", options.window_id, "Target platform window id");
}

std::vector<std::string> split_delimited_values(const std::string& value) {
    std::vector<std::string> parts;
    std::string current;
    for (const char c : value) {
        if (c == ',' || c == '+') {
            if (!current.empty()) {
                parts.push_back(current);
                current.clear();
            }
        } else if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        parts.push_back(current);
    }
    return parts;
}

// An explicit --delivery-mode joins the request's provider fields; Kiseki never picks a delivery mode on its own.
bool add_delivery_mode(std::string& provider_json, const std::string& mode, Io io, const char* command) {
    if (mode.empty()) return true;
    auto fields = nlohmann::json::parse(provider_json, nullptr, false);
    if (!fields.is_object()) {
        io.err << "background cua " << command << " --provider-json must be a JSON object\n";
        return false;
    }
    if (fields.contains("delivery_mode")) {
        io.err << "background cua " << command << " --delivery-mode conflicts with delivery_mode in --provider-json\n";
        return false;
    }
    fields["delivery_mode"] = mode;
    provider_json = fields.dump();
    return true;
}

std::vector<std::string> replace_command_tail(
    const std::vector<std::string>& args,
    std::size_t command_index,
    std::size_t drop_count,
    std::initializer_list<std::string> replacement) {
    std::vector<std::string> normalized;
    normalized.reserve(args.size() + replacement.size());
    normalized.insert(normalized.end(), args.begin(), args.begin() + static_cast<std::ptrdiff_t>(command_index));
    normalized.insert(normalized.end(), replacement.begin(), replacement.end());
    normalized.insert(
        normalized.end(),
        args.begin() + static_cast<std::ptrdiff_t>(command_index + drop_count),
        args.end());
    return normalized;
}

std::size_t first_command_index(const std::vector<std::string>& args) {
    for (std::size_t index = 0; index < args.size(); ++index) {
        const auto& arg = args[index];
        if (arg == "--config" || arg == "--driver-type" || arg == "--driver-arg") {
            if (index + 1 < args.size()) {
                ++index;
            }
            continue;
        }
        if (arg.starts_with("--config=") || arg.starts_with("--driver-type=") || arg.starts_with("--driver-arg=") ||
            arg == "--driver-reverify" || arg.starts_with("--driver-reverify=")) {
            continue;
        }
        return index;
    }
    return args.size();
}

bool has_help_flag(const CLI::App& app, const std::vector<std::string>& args) {
    // Only real help requests may use the help-only background command tree.
    // The same spelling (e.g. --json) can be a flag or take a value on different commands.
    const CLI::App* command = &app;
    for (std::size_t index = 0; index < args.size(); ++index) {
        const auto& arg = args[index];
        if (arg == "--") {
            return false;
        }
        if (arg == "--help" || arg == "-h") {
            return true;
        }
        if (const auto* subcommand = command->get_subcommand_no_throw(arg)) {
            command = subcommand;
        } else if (const auto* option = command->get_option_no_throw(arg); option && option->get_items_expected_min() > 0) {
            ++index;
        }
    }
    return false;
}

// `kiseki --version --json` (either order): CLI11's version flag exits before other flags parse.
bool is_version_json_request(const std::vector<std::string>& args) {
    const auto command_index = first_command_index(args);
    if (args.size() - command_index != 2) {
        return false;
    }
    const auto& first = args[command_index];
    const auto& second = args[command_index + 1];
    return (first == "--version" && second == "--json") || (first == "--json" && second == "--version");
}

nlohmann::json version_json() {
    const auto state = kiseki::core::build_tree_state();
    return nlohmann::json{
        {"version", kiseki::core::version()},
        {"commit", kiseki::core::build_commit()},
        {"tree", kiseki::core::build_tree_state_name(state)},
        {"text", kiseki::core::version_text()},
    };
}

std::vector<std::string> normalize_integrated_commands(const CLI::App& app, const std::vector<std::string>& args) {
    const auto command_index = first_command_index(args);
    if (command_index >= args.size() || args[command_index] != "background" || has_help_flag(app, args)) {
        return args;
    }

    const auto tail_size = args.size() - command_index;
    if (tail_size >= 2 && args[command_index + 1] == "desktop") {
        return replace_command_tail(args, command_index, 2, {"background-desktop"});
    }
    if (tail_size >= 3 && args[command_index + 1] == "window") {
        const auto& action = args[command_index + 2];
        if (action == "screenshot" || action == "capture") {
            return replace_command_tail(args, command_index, 3, {"screenshot", "background-window"});
        }
        if (action == "text") {
            return replace_command_tail(args, command_index, 3, {"input", "background-text"});
        }
        if (action == "key") {
            return replace_command_tail(args, command_index, 3, {"input", "background-key"});
        }
        if (action == "mouse") {
            return replace_command_tail(args, command_index, 3, {"input", "background-mouse"});
        }
        if (action == "drag") {
            return replace_command_tail(args, command_index, 3, {"input", "background-drag"});
        }
    }

    return args;
}

std::string removed_background_command_message(const std::vector<std::string>& args) {
    const auto command_index = first_command_index(args);
    if (command_index >= args.size()) {
        return {};
    }

    const auto tail_size = args.size() - command_index;
    const auto& command = args[command_index];
    if (command == "background" && tail_size >= 2 && args[command_index + 1] == "driver") {
        return "background driver was removed; use background cua <subcommand>";
    }
    if (command == "background-desktop") {
        return "background-desktop was removed; use background desktop <subcommand>";
    }
    if (command == "cua-background" || command == "mac-background") {
        return command + " was removed; use background cua <subcommand>";
    }
    if (command == "screenshot" && tail_size >= 2 && args[command_index + 1] == "background-window") {
        return "screenshot background-window was removed; use background window screenshot";
    }
    if (command == "input" && tail_size >= 2) {
        const auto& subcommand = args[command_index + 1];
        if (subcommand == "background-text") {
            return "input background-text was removed; use background window text";
        }
        if (subcommand == "background-key") {
            return "input background-key was removed; use background window key";
        }
        if (subcommand == "background-mouse") {
            return "input background-mouse was removed; use background window mouse";
        }
        if (subcommand == "background-drag") {
            return "input background-drag was removed; use background window drag";
        }
    }

    return {};
}

std::vector<kiseki::platform::input::MousePoint> read_mouse_points_file(const std::filesystem::path& path) {
    constexpr std::uintmax_t kMaxPointsFileBytes = 16ULL * 1024ULL * 1024ULL;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        throw std::runtime_error{"mouse path file does not exist or is not a regular file: " + path_to_utf8(path)};
    }
    const auto file_size = std::filesystem::file_size(path, ec);
    if (ec || file_size > kMaxPointsFileBytes) {
        throw std::runtime_error{"mouse path file exceeds maximum supported size: " + path_to_utf8(path)};
    }
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        throw std::runtime_error{"failed to open mouse path file: " + path_to_utf8(path)};
    }

    std::vector<kiseki::platform::input::MousePoint> points;
    std::string line;
    int line_number = 0;
    while (std::getline(file, line)) {
        ++line_number;
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == '#') {
            continue;
        }
        const auto last = line.find_last_not_of(" \t\r\n");
        std::istringstream stream{line.substr(first, last - first + 1)};
        int x = 0;
        int y = 0;
        if (!(stream >> x >> y)) {
            throw std::runtime_error{"invalid mouse path syntax at line " + std::to_string(line_number)};
        }
        std::int64_t time_ms = -1;
        stream >> std::ws;
        if (!stream.eof() && (!(stream >> time_ms) || time_ms < 0)) {
            throw std::runtime_error{"invalid mouse path timestamp at line " + std::to_string(line_number)};
        }
        stream >> std::ws;
        if (!stream.eof())
            throw std::runtime_error{"extra mouse path fields at line " + std::to_string(line_number)};
        if (!points.empty() && ((points.front().time_ms < 0) != (time_ms < 0) || time_ms < points.back().time_ms)) {
            throw std::runtime_error{"mouse path timestamps must be present on every point and non-decreasing"};
        }
        if (time_ms >
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::duration::max()).count() /
                2) {
            throw std::runtime_error{"mouse path timestamp exceeds the monotonic clock range"};
        }
        points.push_back(kiseki::platform::input::MousePoint{.x = x, .y = y, .time_ms = time_ms});
    }

    if (points.size() < 2) {
        throw std::runtime_error{"mouse path file requires at least two points"};
    }
    if (points.front().time_ms > 0)
        throw std::runtime_error{"first drag timestamp must be 0"};
    return points;
}

struct MacroStep {
    std::string type;
    std::string key;
    std::string keys;
    std::string text;
    std::filesystem::path text_file;
    std::filesystem::path path;
    std::filesystem::path output_path;
    std::string backend = "auto";
    std::string click = "none";
    TargetOptions target;
    int dx = 0;
    int dy = 0;
    int x = 0;
    int y = 0;
    bool absolute = false;
    bool has_x = false;
    bool has_y = false;
    std::uint32_t ms = 0;
    std::string action = "tap";
    std::string button = "left";
    std::string modifiers;
    std::string held_buttons;
    std::string receiver_window_id;
    int hold_ms = 0;
    int click_count = 1;
    int click_interval_ms = 100;
    int wheel = 0;
    int hwheel = 0;
    int step_delay_ms = 2;
    int start_hold_ms = 0;
    int end_hold_ms = 0;
    int at_ms = -1;
    std::vector<kiseki::platform::input::MousePoint> points;
    std::shared_ptr<kiseki::platform::input::BackgroundMouseBinding> background_binding;
};

std::string required_string(const nlohmann::json& object, const char* key, std::string_view context) {
    if (!object.contains(key) || !object.at(key).is_string()) {
        throw std::runtime_error{std::string{context} + " requires string field '" + key + "'"};
    }
    return object.at(key).get<std::string>();
}

std::string optional_string(const nlohmann::json& object, const char* key, std::string fallback) {
    if (!object.contains(key)) {
        return fallback;
    }
    if (!object.at(key).is_string()) {
        throw std::runtime_error{"macro field '" + std::string{key} + "' must be a string"};
    }
    return object.at(key).get<std::string>();
}

int optional_int(const nlohmann::json& object, const char* key, int fallback) {
    if (!object.contains(key)) {
        return fallback;
    }
    if (!object.at(key).is_number_integer()) {
        throw std::runtime_error{"macro field '" + std::string{key} + "' must be an integer"};
    }
    const auto &value = object.at(key);
    if ((value.is_number_unsigned() &&
         value.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) ||
        (!value.is_number_unsigned() && (value.get<std::int64_t>() < std::numeric_limits<int>::min() ||
                                         value.get<std::int64_t>() > std::numeric_limits<int>::max()))) {
        throw std::runtime_error{"macro integer out of range: " + std::string{key}};
    }
    return value.get<int>();
}

std::uint32_t required_non_negative_ms(const nlohmann::json& object) {
    const int value = optional_int(object, "ms", -1);
    if (value < 0) {
        throw std::runtime_error{"sleep step requires non-negative integer field 'ms'"};
    }
    return static_cast<std::uint32_t>(value);
}

bool optional_bool(const nlohmann::json& object, const char* key, bool fallback) {
    if (!object.contains(key)) {
        return fallback;
    }
    if (!object.at(key).is_boolean()) {
        throw std::runtime_error{"macro field '" + std::string{key} + "' must be a boolean"};
    }
    return object.at(key).get<bool>();
}

TargetOptions required_target_options(const nlohmann::json& object) {
    const int pid = optional_int(object, "targetPid", 0);
    if (pid < 0)
        throw std::runtime_error{"targetPid must be non-negative"};
    const auto target = TargetOptions{
        .title = optional_string(object, "targetTitle", ""),
        .pid = static_cast<std::uint32_t>(pid),
        .window_id = optional_string(object, "targetWindowId", ""),
    };
    if (!target.pid && target.title.empty() && target.window_id.empty())
        throw std::runtime_error{"background step requires targetTitle, targetPid or targetWindowId"};
    return target;
}

void require_no_partial_mouse_position(const MacroStep& step) {
    if (step.has_x != step.has_y) {
        throw std::runtime_error{"mouse step requires both x and y"};
    }
    if (step.absolute && !(step.has_x && step.has_y)) {
        throw std::runtime_error{"mouse step requires both x and y when absolute is true"};
    }
}

MacroStep parse_macro_step(const nlohmann::json& step_json, std::size_t index) {
    if (!step_json.is_object()) {
        throw std::runtime_error{"macro step " + std::to_string(index + 1) + " must be an object"};
    }

    MacroStep step;
    const std::string context = "macro step " + std::to_string(index + 1);
    step.type = required_string(step_json, "type", context);
    step.backend = optional_string(step_json, "backend", "auto");

    if (step.backend != "auto" && step.backend != "driver" && step.backend != "system")
        throw std::runtime_error{"invalid input backend"};
    step.at_ms = optional_int(step_json, "atMs", -1);
    if (step_json.contains("atMs") && step.at_ms < 0)
        throw std::runtime_error{"atMs must be non-negative"};
    std::set<std::string> allowed{"type", "atMs", "description"};
    if (step.type == "key" || step.type == "combo" || step.type == "mouse" || step.type == "drag")
        allowed.insert("backend");
    const auto fields = [&](std::initializer_list<const char *> names) {
        for (const auto *name : names)
            allowed.insert(name);
    };
    const auto duration = [&](const char *name, int fallback = 0) {
        const int value = optional_int(step_json, name, fallback);
        if (value < 0)
            throw std::runtime_error{std::string{name} + " must be non-negative"};
        return value;
    };
    const auto validate_keys = [&](const std::string &keys) {
        std::istringstream stream{keys};
        std::string key;
        if (keys.empty() || keys.back() == '+')
            throw std::runtime_error{"empty key name"};
        while (std::getline(stream, key, '+'))
            if (!kiseki::platform::input::key_supported(key))
                throw std::runtime_error{"unsupported key: " + key};
    };

    if (step.type == "key") {
        fields({"key", "action", "holdMs"});
        step.key = required_string(step_json, "key", "key step");
        validate_keys(step.key);
        if (step.key.find('+') != std::string::npos)
            throw std::runtime_error{"key step accepts one key; use combo"};
        step.action = optional_string(step_json, "action", "tap");
        if (step.action != "tap" && step.action != "down" && step.action != "up")
            throw std::runtime_error{"key action must be tap, down, or up"};
        step.hold_ms = duration("holdMs");
        if (step.action != "tap" && step.hold_ms)
            throw std::runtime_error{"holdMs requires tap; use sleep between down and up"};
    } else if (step.type == "combo") {
        fields({"keys", "holdMs"});
        step.keys = required_string(step_json, "keys", "combo step");
        validate_keys(step.keys);
        step.hold_ms = duration("holdMs");
    } else if (step.type == "text") {
        fields({"text", "file"});
        const bool has_text = step_json.contains("text");
        const bool has_file = step_json.contains("file");
        if (has_text == has_file) {
            throw std::runtime_error{"text step requires exactly one of text or file"};
        }
        if (has_text) {
            step.text = required_string(step_json, "text", "text step");
        } else {
            step.text_file = required_string(step_json, "file", "text step");
        }
    } else if (step.type == "mouse" || step.type == "background-mouse") {
        fields(
            {"dx", "dy", "x", "y", "absolute", "click", "clickCount", "clickIntervalMs", "holdMs", "wheel", "hwheel"});
        if (step.type == "background-mouse") {
            fields({"targetTitle", "targetPid", "targetWindowId", "heldButtons", "receiverWindowId"});
            step.target = required_target_options(step_json);
            step.held_buttons = optional_string(step_json, "heldButtons", "");
            if (!kiseki::platform::input::held_buttons_supported(step.held_buttons))
                throw std::runtime_error{"invalid heldButtons"};
            step.receiver_window_id = optional_string(step_json, "receiverWindowId", "");
            if (!step_json.contains("x") || !step_json.contains("y"))
                throw std::runtime_error{"background-mouse requires x and y"};
            for (const auto *field : {"dx", "dy", "absolute", "wheel", "hwheel", "backend"})
                if (step_json.contains(field))
                    throw std::runtime_error{"unsupported background-mouse field: " + std::string{field}};
        }
        step.click_count = optional_int(step_json, "clickCount", 1);
        if (step.click_count < 1)
            throw std::runtime_error{"clickCount must be positive"};
        step.click_interval_ms = duration("clickIntervalMs", 100);
        step.hold_ms = duration("holdMs");
        step.wheel = optional_int(step_json, "wheel", 0);
        step.hwheel = optional_int(step_json, "hwheel", 0);
        step.dx = optional_int(step_json, "dx", 0);
        step.dy = optional_int(step_json, "dy", 0);
        step.has_x = step_json.contains("x");
        step.has_y = step_json.contains("y");
        step.x = optional_int(step_json, "x", 0);
        step.y = optional_int(step_json, "y", 0);
        step.absolute = optional_bool(step_json, "absolute", step.has_x && step.has_y);
        step.click = optional_string(step_json, "click", "none");
        require_no_partial_mouse_position(step);
        if (step.has_x && !step.absolute)
            throw std::runtime_error{"relative mouse movement requires dx and dy instead of x and y"};
        const std::set<std::string> clicks{"none",      "left",    "right",      "middle",   "x1",          "x2",
                                           "left-down", "left-up", "right-down", "right-up", "middle-down", "middle-up",
                                           "x1-down",   "x1-up",   "x2-down",    "x2-up"};
        if (!clicks.contains(step.click))
            throw std::runtime_error{"unsupported click: " + step.click};
        if ((step.click == "none" || step.click.find('-') != std::string::npos) &&
            (step.click_count != 1 || step.hold_ms))
            throw std::runtime_error{"clickCount and holdMs require a complete click"};
    } else if (step.type == "drag" || step.type == "background-drag") {
        fields({"file", "button", "stepDelayMs", "startHoldMs", "endHoldMs"});
        step.path = required_string(step_json, "file", "drag step");
        step.button = optional_string(step_json, "button", "left");
        if (step.button != "left" && step.button != "right" && step.button != "middle" && step.button != "x1" &&
            step.button != "x2")
            throw std::runtime_error{"unsupported drag button"};
        step.step_delay_ms = duration("stepDelayMs", 2);
        step.start_hold_ms = duration("startHoldMs");
        step.end_hold_ms = duration("endHoldMs");
        if (step.type == "background-drag") {
            fields({"targetTitle", "targetPid", "targetWindowId"});
            step.target = required_target_options(step_json);
        } else {
            fields({"modifiers"});
            step.modifiers = optional_string(step_json, "modifiers", "");
            if (!step.modifiers.empty())
                validate_keys(step.modifiers);
        }
    } else if (step.type == "background-screenshot") {
        fields({"output", "targetTitle", "targetPid", "targetWindowId"});
        step.output_path = required_string(step_json, "output", "background-screenshot step");
        step.target = required_target_options(step_json);
    } else if (step.type == "screenshot") {
        fields({"output"});
        step.output_path = required_string(step_json, "output", "screenshot step");
    } else if (step.type == "sleep") {
        fields({"ms"});
        step.ms = required_non_negative_ms(step_json);
    } else {
        throw std::runtime_error{"unsupported macro step type: " + step.type};
    }

    if (step.type == "screenshot" || step.type == "background-screenshot") {
        const auto error = kiseki::platform::capture::image_output_path_error(step.output_path);
        if (!error.empty())
            throw std::runtime_error{error};
    }
    for (const auto &[name, value] : step_json.items()) {
        if (!allowed.contains(name))
            throw std::runtime_error{context + " has unknown field '" + name + "'"};
    }

    return step;
}

std::vector<MacroStep> read_macro_file(const std::filesystem::path& path) {
    nlohmann::json json;
    try {
        json = nlohmann::json::parse(read_text_file(path));
    } catch (const std::exception& error) {
        throw std::runtime_error{"failed to parse macro file: " + std::string{error.what()}};
    }

    if (!json.is_object()) {
        throw std::runtime_error{"macro file must contain a JSON object"};
    }
    if (!json.contains("steps") || !json.at("steps").is_array()) {
        throw std::runtime_error{"macro requires steps array"};
    }
    const auto& steps_json = json.at("steps");
    if (steps_json.empty()) {
        throw std::runtime_error{"macro requires at least one step"};
    }

    std::vector<MacroStep> steps;
    steps.reserve(steps_json.size());
    for (std::size_t index = 0; index < steps_json.size(); ++index) {
        steps.push_back(parse_macro_step(steps_json.at(index), index));
    }
    int previous_at_ms = -1;
    for (auto &step : steps) {
        if (step.at_ms >= 0) {
            if (step.at_ms < previous_at_ms)
                throw std::runtime_error{"atMs must be non-decreasing"};
            previous_at_ms = step.at_ms;
        }
        // Resolve every input before any side effects, retaining the exact data used.
        if (!step.text_file.empty())
            step.text = read_text_file(step.text_file);
        if (!step.path.empty())
            step.points = read_mouse_points_file(step.path);
    }
    return steps;
}

int validate_macro_command(const MacroOptions& options, Io io) {
    try {
        static_cast<void>(read_macro_file(options.path));
    } catch (const std::exception& error) {
        io.err << error.what() << '\n';
        return 2;
    }

    io.out << "macro is valid\n";
    return 0;
}

int run_macro_step(
    const MacroStep& step,
    std::size_t index,
    Dependencies& dependencies,
    Io io) {
    const auto missing_backend = [&](std::string_view name) {
        io.err << "macro step " << (index + 1) << " failed: " << name << " backend is not configured\n";
        return 2;
    };

    int code = 0;
    if (step.type == "key") {
        if (!dependencies.input_key) return missing_backend("input key");
        code = dependencies.input_key(
            InputKeyOptions{.key = step.key, .backend = step.backend, .action = step.action, .hold_ms = step.hold_ms},
            io);
    } else if (step.type == "combo") {
        if (!dependencies.input_combo) return missing_backend("input combo");
        code = dependencies.input_combo(
            InputComboOptions{.keys = step.keys, .backend = step.backend, .hold_ms = step.hold_ms}, io);
    } else if (step.type == "text") {
        if (!dependencies.input_text) return missing_backend("input text");
        InputTextOptions options{
            .text = step.text,
            .text_file = step.text_file,
        };
        code = dependencies.input_text(options, io);
    } else if (step.type == "mouse") {
        if (!dependencies.input_mouse) return missing_backend("input mouse");
        code = dependencies.input_mouse(
            InputMouseOptions{
                .dx = step.dx,
                .dy = step.dy,
                .x = step.x,
                .y = step.y,
                .absolute = step.absolute,
                .backend = step.backend,
                .click = step.click,
                .click_count = step.click_count,
                .click_interval_ms = step.click_interval_ms,
                .hold_ms = step.hold_ms,
                .wheel = step.wheel,
                .hwheel = step.hwheel,
            },
            io);
    } else if (step.type == "drag") {
        if (!dependencies.input_drag) return missing_backend("input drag");
        code = dependencies.input_drag(
            InputDragOptions{
                .path = step.path,
                .backend = step.backend,
                .step_delay_ms = step.step_delay_ms,
                .start_hold_ms = step.start_hold_ms,
                .end_hold_ms = step.end_hold_ms,
                .button = step.button,
                .modifiers = step.modifiers,
                .points = step.points,
            },
            io);
    } else if (step.type == "background-mouse") {
        if (!dependencies.input_background_mouse)
            return missing_backend("background mouse");
        code = dependencies.input_background_mouse(BackgroundMouseOptions{.target = step.target,
                                                                          .x = step.x,
                                                                          .y = step.y,
                                                                          .click = step.click,
                                                                          .held_buttons = step.held_buttons,
                                                                          .receiver_window_id = step.receiver_window_id,
                                                                          .click_count = step.click_count,
                                                                          .click_interval_ms = step.click_interval_ms,
                                                                          .hold_ms = step.hold_ms,
                                                                          .binding = step.background_binding},
                                                   io);
    } else if (step.type == "background-drag") {
        if (!dependencies.input_background_drag) return missing_backend("background drag");
        code = dependencies.input_background_drag(BackgroundDragOptions{.target = step.target,
                                                                        .path = step.path,
                                                                        .button = step.button,
                                                                        .step_delay_ms = step.step_delay_ms,
                                                                        .start_hold_ms = step.start_hold_ms,
                                                                        .end_hold_ms = step.end_hold_ms,
                                                                        .points = step.points},
                                                  io);
    } else if (step.type == "background-screenshot") {
        if (!dependencies.capture_background_window) return missing_backend("background screenshot");
        code = dependencies.capture_background_window(ScreenshotBackgroundWindowOptions{.target = step.target, .output_path = step.output_path}, io);
    } else if (step.type == "screenshot") {
        if (!dependencies.capture_desktop) return missing_backend("screenshot");
        code = dependencies.capture_desktop(ScreenshotDesktopOptions{.output_path = step.output_path}, io);
    } else if (step.type == "sleep") {
        code = kiseki::platform::input::wait_input_ms(static_cast<int>(step.ms)) ? 0 : 2;
    }

    if (code != 0) {
        io.err << "macro step " << (index + 1) << " failed\n";
    }
    return code;
}

int run_macro_command(const MacroOptions& options, Dependencies& dependencies, Io io) {
    kiseki::platform::input::InputCancellationScope cancellation;
    std::vector<MacroStep> steps;
    try {
        steps = read_macro_file(options.path);
    } catch (const std::exception& error) {
        io.err << error.what() << '\n';
        return 2;
    }

    using namespace kiseki::platform::input;
    ReleaseStack releases;
    using Selector = std::tuple<std::string, std::uint32_t, std::string>;
    std::map<Selector, std::shared_ptr<BackgroundMouseBinding>> background_bindings;
    const auto cleanup_result = [&](int code) {
        const auto result = releases.finish({code == 0, code, "", ""});
        if (!result.error.empty())
            io.err << result.error << '\n';
        return result.code;
    };
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t index = 0; index < steps.size(); ++index) {
        auto &step = steps[index];
        if (input_cancelled() ||
            (step.at_ms >= 0 && !wait_until_input(start + std::chrono::milliseconds(step.at_ms)))) {
            io.err << "input cancelled\n";
            return cleanup_result(2);
        }
        int code;
        const Selector selector{step.target.title, step.target.pid, step.target.window_id};
        if (step.type == "background-mouse") {
            const auto found = background_bindings.find(selector);
            if (found != background_bindings.end())
                step.background_binding = found->second;
            else if (step.click.ends_with("-down")) {
                step.background_binding = std::make_shared<BackgroundMouseBinding>();
                background_bindings.emplace(selector, step.background_binding);
            }
        }
        try {
            code = run_macro_step(step, index, dependencies, io);
        } catch (const std::exception &error) {
            io.err << error.what() << '\n';
            return cleanup_result(2);
        }
        if (code != 0)
            return cleanup_result(code);
        if (step.type == "background-mouse" && step.click.ends_with("-up") && step.background_binding &&
            step.background_binding->buttons.empty())
            background_bindings.erase(selector);
        if (step.type == "key" && step.action == "down") {
            releases.add(step.key, [&, step] {
                const int result = dependencies.input_key(
                    InputKeyOptions{.key = step.key, .backend = step.backend, .action = "up", .cleanup_only = true},
                    io);
                return kiseki::platform::OperationResult{result == 0, result, "", result ? "key release failed" : ""};
            });
        } else if ((step.type == "mouse" || step.type == "background-mouse") && step.click.ends_with("-down")) {
            releases.add(step.click, [&, step] {
                const auto up = step.click.substr(0, step.click.size() - 5) + "-up";
                const int result = step.type == "mouse"
                                       ? dependencies.input_mouse(InputMouseOptions{.dx = 0,
                                                                                    .dy = 0,
                                                                                    .x = 0,
                                                                                    .y = 0,
                                                                                    .absolute = false,
                                                                                    .backend = step.backend,
                                                                                    .click = up,
                                                                                    .cleanup_only = true},
                                                                  io)
                                       : dependencies.input_background_mouse(
                                             BackgroundMouseOptions{.target = step.target,
                                                                    .x = step.x,
                                                                    .y = step.y,
                                                                    .click = up,
                                                                    .receiver_window_id = step.receiver_window_id,
                                                                    .cleanup_only = true,
                                                                    .binding = step.background_binding},
                                             io);
                return kiseki::platform::OperationResult{result == 0, result, "",
                                                         result ? "button release failed" : ""};
            });
        }
    }
    const int cleaned = cleanup_result(0);
    if (cleaned != 0)
        return cleaned;

    io.out << "macro completed " << steps.size() << " steps\n";
    return 0;
}

}

Dependencies default_dependencies() {
    return Dependencies{
        .launch_config_ui =
            [](const WebUiLaunchOptions &options, const std::filesystem::path &config_path, Io io) {
                kiseki::webui::WebServer server{config_path, kiseki::platform::runtime_capabilities};
                return server.listen(
                    options.host,
                    options.port,
                    options.allow_non_loopback,
                    [&io](const std::string& url) {
                        io.out << "Serving configuration UI at " << url << '\n';
                        io.out.flush();
                    });
            },
        .list_targets =
            [](const TargetListOptions &options, Io io) {
                return print_target_list_result(kiseki::platform::target::list_windows(to_target_query(options.filter)),
                                                io);
            },
        .inspect_target =
            [](const TargetInspectOptions &options, Io io) {
                return print_target_inspect_result(
                    kiseki::platform::target::inspect_window(to_target_query(options.target)), io);
            },
        .observe_ui =
            [](const ObserveUiOptions &options, Io io) {
                return print_observe_ui_result(
                    kiseki::platform::observe::observe_ui(kiseki::platform::observe::UiObservationOptions{
                        .target = to_target_query(options.target),
                        .provider = options.provider,
                        .max_depth = options.max_depth,
                        .max_elements = options.max_elements,
                    }),
                    io);
            },
        .capture_desktop =
            [](const ScreenshotDesktopOptions &options, Io io) {
                return print_capture_result(kiseki::platform::capture::capture_desktop_bmp(options.output_path), io,
                                            options.json);
            },
        .capture_burst =
            [](const ScreenshotBurstOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::capture::capture_burst_bmp(kiseki::platform::capture::BurstOptions{
                        .output_directory = options.output_directory,
                        .prefix = options.prefix,
                        .frames = options.frames,
                        .fps = options.fps,
                    }),
                    io);
            },
        .capture_window =
            [](const ScreenshotWindowOptions &options, Io io) {
                return print_capture_result(
                    kiseki::platform::capture::capture_window_bmp(to_target_query(options.target), options.output_path),
                    io, options.json);
            },
        .capture_background_window =
            [](const ScreenshotBackgroundWindowOptions &options, Io io) {
                return print_capture_result(kiseki::platform::capture::capture_background_window_bmp(
                                                to_target_query(options.target), options.output_path),
                                            io, options.json);
            },
        .capture_window_burst =
            [](const ScreenshotWindowBurstOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::capture::capture_window_burst_bmp(kiseki::platform::capture::WindowBurstOptions{
                        .target = to_target_query(options.target),
                        .output_directory = options.output_directory,
                        .prefix = options.prefix,
                        .frames = options.frames,
                        .fps = options.fps,
                    }),
                    io);
            },
        .input_key =
            [](const InputKeyOptions &options, Io io) {
                if (options.action == "tap")
                    return print_operation_result(
                        kiseki::platform::input::tap_key(options.key, options.backend, options.hold_ms), io);
                if (options.hold_ms != 0) {
                    io.err << "hold-ms requires tap; use a sequence to wait between down and up\n";
                    return 2;
                }
                if (options.action != "down" && options.action != "up") {
                    io.err << "key action must be tap, down, or up\n";
                    return 2;
                }
                return print_operation_result(kiseki::platform::input::key_action(options.key, options.action == "down",
                                                                                  options.backend,
                                                                                  options.cleanup_only),
                                              io);
            },
        .input_combo =
            [](const InputComboOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::input::key_combo(options.keys, options.backend, options.hold_ms), io);
            },
        .input_text =
            [](const InputTextOptions &options, Io io) {
                return print_operation_result(kiseki::platform::input::type_text(options.text), io);
            },
        .input_mouse =
            [](const InputMouseOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::input::mouse_action(kiseki::platform::input::MouseOptions{
                        .dx = options.dx,
                        .dy = options.dy,
                        .x = options.x,
                        .y = options.y,
                        .absolute = options.absolute,
                        .backend = options.backend,
                        .click = options.click,
                        .click_count = options.click_count,
                        .click_interval_ms = options.click_interval_ms,
                        .hold_ms = options.hold_ms,
                        .wheel = options.wheel,
                        .hwheel = options.hwheel,
                        .cleanup_only = options.cleanup_only,
                    }),
                    io);
            },
        .input_drag =
            [](const InputDragOptions &options, Io io) {
                try {
                    return print_operation_result(
                        kiseki::platform::input::mouse_drag_absolute(
                            options.points.empty() ? read_mouse_points_file(options.path) : options.points,
                            options.backend, options.step_delay_ms, options.start_hold_ms, options.end_hold_ms,
                            options.button, options.modifiers),
                        io);
                } catch (const std::exception &error) {
                    io.err << error.what() << '\n';
                    return 2;
                }
            },
        .input_background_text =
            [](const BackgroundTextOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::input::background_type_text(to_target_query(options.target), options.text), io);
            },
        .input_background_key =
            [](const BackgroundKeyOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::input::background_tap_key(to_target_query(options.target), options.key), io);
            },
        .input_background_mouse =
            [](const BackgroundMouseOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::input::background_mouse_action(kiseki::platform::input::BackgroundMouseOptions{
                        .target = to_target_query(options.target),
                        .x = options.x,
                        .y = options.y,
                        .click = options.click,
                        .held_buttons = options.held_buttons,
                        .receiver_window_id = options.receiver_window_id,
                        .click_count = options.click_count,
                        .click_interval_ms = options.click_interval_ms,
                        .hold_ms = options.hold_ms,
                        .cleanup_only = options.cleanup_only,
                        .binding = options.binding,
                    }),
                    io);
            },
        .input_background_drag =
            [](const BackgroundDragOptions &options, Io io) {
                try {
                    return print_operation_result(
                        kiseki::platform::input::background_mouse_drag(kiseki::platform::input::BackgroundDragOptions{
                            .target = to_target_query(options.target),
                            .points = options.points.empty() ? read_mouse_points_file(options.path) : options.points,
                            .button = options.button,
                            .step_delay_ms = options.step_delay_ms,
                            .start_hold_ms = options.start_hold_ms,
                            .end_hold_ms = options.end_hold_ms,
                        }),
                        io);
                } catch (const std::exception &error) {
                    io.err << error.what() << '\n';
                    return 2;
                }
            },
        .background_desktop_start =
            [](const BackgroundDesktopStartOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::start_background_desktop(
                                                  kiseki::platform::session::BackgroundDesktopStartOptions{
                                                      .display = options.display,
                                                      .state_directory = options.state_directory,
                                                      .width = options.width,
                                                      .height = options.height,
                                                      .depth = options.depth,
                                                  }),
                                              io);
            },
        .background_desktop_stop =
            [](const BackgroundDesktopStopOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::stop_background_desktop(
                                                  kiseki::platform::session::BackgroundDesktopStopOptions{
                                                      .display = options.display,
                                                      .state_directory = options.state_directory,
                                                  }),
                                              io);
            },
        .background_desktop_launch =
            [](const BackgroundDesktopLaunchOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::launch_in_background_desktop(
                                                  kiseki::platform::session::BackgroundDesktopLaunchOptions{
                                                      .display = options.display,
                                                      .command = options.command,
                                                      .state_directory = options.state_directory,
                                                  }),
                                              io);
            },
        .background_desktop_screenshot =
            [](const BackgroundDesktopScreenshotOptions &options, Io io) {
                return print_capture_result(kiseki::platform::session::screenshot_background_desktop(
                                                kiseki::platform::session::BackgroundDesktopScreenshotOptions{
                                                    .display = options.display,
                                                    .output_path = options.output_path,
                                                    .state_directory = options.state_directory,
                                                }),
                                            io, options.json);
            },
        .background_desktop_text =
            [](const BackgroundDesktopTextOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::text_background_desktop(
                                                  kiseki::platform::session::BackgroundDesktopTextOptions{
                                                      .display = options.display,
                                                      .text = options.text,
                                                      .state_directory = options.state_directory,
                                                  }),
                                              io);
            },
        .background_desktop_key =
            [](const BackgroundDesktopKeyOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::key_background_desktop(
                                                  kiseki::platform::session::BackgroundDesktopKeyOptions{
                                                      .display = options.display,
                                                      .key = options.key,
                                                      .state_directory = options.state_directory,
                                                  }),
                                              io);
            },
        .background_desktop_mouse =
            [](const BackgroundDesktopMouseOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::mouse_background_desktop(
                                                  kiseki::platform::session::BackgroundDesktopMouseOptions{
                                                      .display = options.display,
                                                      .x = options.x,
                                                      .y = options.y,
                                                      .click = options.click,
                                                      .state_directory = options.state_directory,
                                                  }),
                                              io);
            },
        .background_desktop_status =
            [](const BackgroundDesktopStatusOptions &options, Io io) {
                return print_background_desktop_status(kiseki::platform::session::background_desktop_status(
                                                           kiseki::platform::session::BackgroundDesktopStatusOptions{
                                                               .display = options.display,
                                                               .state_directory = options.state_directory,
                                                           }),
                                                       options.json, io);
            },
        .cua_control = [](const CuaControlOptions& options, Io io) {
            using namespace kiseki::platform::session;
            if (options.operation == "providers") return print_operation_result(cua_providers(), io);
            if (options.operation == "companion")
                return print_operation_result(cua_companion_stdio(options.tool, options.driver_arguments), io);
            if (options.operation == "setup") return print_operation_result(cua_setup(!options.no_update, options.startup_wait_ms), io);
            if (options.operation == "update") return print_operation_result(cua_update(options.apply), io);
            if (options.operation == "driver") return print_operation_result(cua_driver_stdio(options.driver_arguments), io);
            if (options.operation == "tools" && !options.json_schema) return print_operation_result(cua_driver_command({"list-tools"}), io);
            if (options.operation == "describe" && !options.json_schema) return print_operation_result(cua_driver_command({"describe", options.tool}), io);
            try {
                if (options.operation == "catalog" || options.json_schema) {
                    auto result = cua_driver_command({"dump-docs", "--type", options.json_schema ? "mcp" : "all"});
                    if (!result.ok) return print_operation_result(result, io);
                    auto doc = nlohmann::json::parse(result.message);
                    const auto& tools = options.json_schema ? doc.at("tools") : doc.at("mcp").at("tools");
                    if (!tools.is_array()) throw std::runtime_error("invalid Driver tool catalog");
                    if (options.operation == "describe") {
                        for (const auto& tool : tools)
                            if (tool.at("name") == options.tool) { io.out << tool.dump(2) << '\n'; return 0; }
                        io.err << "Unknown tool: " << options.tool << '\n';
                        return 64;
                    }
                    if (!options.json_schema) {
                        auto& bridge = doc["kiseki"];
                        bridge["reference_version"] = cua::reference_version;
                        bridge["tool_routes"] = nlohmann::json::object();
                        for (const auto& tool : tools) {
                            const auto name = tool.at("name").get<std::string>();
                            std::string route = "tool " + name;
                            for (const auto& entry : cua::shortcuts) {
                                if (name != entry.name) continue;
                                route = *entry.group ? std::string(entry.group) + " " + entry.verb : entry.verb;
                                break;
                            }
                            bridge["tool_routes"][name] = route;
                        }
                        bridge["cli_routes"] = nlohmann::json::object();
                        for (const auto& command : doc.at("cli").at("commands")) {
                            const auto name = command.at("name").get<std::string>();
                            std::string route = "driver -- " + name;
                            for (const auto& entry : cua::native_commands)
                                if (name == entry.name) route = entry.verb;
                            bridge["cli_routes"][name] = route;
                        }
                    }
                    result.message = doc.dump(2);
                    return print_operation_result(result, io);
                }
                auto arguments = [&]() {
                    if (options.arguments_file.empty()) return nlohmann::json::parse(options.json_arguments);
                    if (options.arguments_file == "-") return nlohmann::json::parse(std::cin);
                    std::ifstream file(options.arguments_file, std::ios::binary);
                    if (!file) throw std::runtime_error("cannot read CUA argument file: " + options.arguments_file.string());
                    return nlohmann::json::parse(file);
                }();
                if (!arguments.is_object()) throw std::runtime_error("CUA arguments must be a JSON object");
                if (!options.session.empty()) {
                    if (arguments.contains("session")) throw std::runtime_error("--session conflicts with session in JSON");
                    arguments["session"] = options.session;
                }
                return print_operation_result(options.default_session ? cua_session_call(options.tool, arguments, options.output_path) : cua_call(options.tool, arguments, options.output_path), io);
            } catch (const std::exception& error) { io.err << error.what() << '\n'; return 2; }
        },
        .mac_background_status =
            [](const MacBackgroundStatusOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_status(options.prompt), io);
            },
        .mac_background_launch =
            [](const MacBackgroundLaunchOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::session::macos_cua_launch(kiseki::platform::session::MacCuaLaunchOptions{
                        .bundle_id = options.bundle_id,
                        .name = options.name,
                        .urls = options.urls,
                        .creates_new_instance = options.new_instance,
                        .additional_arguments = options.arguments,
                        .launch_path = options.launch_path,
                        .aumid = options.aumid,
                        .path = options.path,
                    }),
                    io);
            },
        .mac_background_windows =
            [](const MacBackgroundWindowsOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_list_windows(
                                                  kiseki::platform::session::MacCuaWindowListOptions{
                                                      .pid = options.pid,
                                                      .has_pid = options.has_pid,
                                                      .on_screen_only = options.on_screen_only,
                                                      .app = options.app,
                                                  }),
                                              io);
            },
        .mac_background_state =
            [](const MacBackgroundStateOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_window_state(
                                                  kiseki::platform::session::MacCuaWindowStateOptions{
                                                      .pid = options.pid,
                                                      .window_id = options.window_id,
                                                      .output_path = options.output_path,
                                                      .query = options.query,
                                                      .provider_json = options.provider_json,
                                                      .max_elements = options.max_elements,
                                                      .max_depth = options.max_depth,
                                                      .timeout_ms = options.timeout_ms,
                                                      .max_image_dimension = options.max_image_dimension,
                                                      .tree_format = options.tree_format,
                                                      .since = options.since,
                                                      .full_output = options.full_output,
                                                      .no_tree = options.no_tree,
                                                      .verbose = options.verbose,
                                                  }),
                                              io);
            },
        .mac_background_screenshot =
            [](const MacBackgroundScreenshotOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::session::macos_cua_screenshot(kiseki::platform::session::MacCuaScreenshotOptions{
                        .window_id = options.window_id,
                        .pid = options.pid,
                        .output_path = options.output_path,
                        .format = options.format,
                        .quality = options.quality,
                        .max_image_dimension = options.max_image_dimension,
                    }),
                    io);
            },
        .mac_background_click =
            [](const MacBackgroundClickOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::session::macos_cua_click(kiseki::platform::session::MacCuaClickOptions{
                        .pid = options.pid,
                        .window_id = options.window_id,
                        .has_window_id = options.has_window_id,
                        .element_index = options.element_index,
                        .has_element_index = options.has_element_index,
                        .snapshot_id = options.snapshot_id,
                        .element_token = options.element_token,
                        .x = options.x,
                        .y = options.y,
                        .has_xy = options.has_xy,
                        .button = options.button,
                        .modifiers = options.modifiers,
                        .provider_json = options.provider_json,
                    }),
                    io);
            },
        .mac_background_text =
            [](const MacBackgroundTextOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::session::macos_cua_type_text(kiseki::platform::session::MacCuaTextOptions{
                        .pid = options.pid,
                        .text = options.text,
                        .window_id = options.window_id,
                        .has_window_id = options.has_window_id,
                        .element_index = options.element_index,
                        .has_element_index = options.has_element_index,
                        .snapshot_id = options.snapshot_id,
                        .element_token = options.element_token,
                        .delay_ms = options.delay_ms,
                        .provider_json = options.provider_json,
                    }),
                    io);
            },
        .mac_background_key =
            [](const MacBackgroundKeyOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::session::macos_cua_press_key(kiseki::platform::session::MacCuaKeyOptions{
                        .pid = options.pid,
                        .key = options.key,
                        .window_id = options.window_id,
                        .has_window_id = options.has_window_id,
                        .element_index = options.element_index,
                        .has_element_index = options.has_element_index,
                        .snapshot_id = options.snapshot_id,
                        .element_token = options.element_token,
                        .modifiers = options.modifiers,
                        .provider_json = options.provider_json,
                    }),
                    io);
            },
        .mac_background_hotkey =
            [](const MacBackgroundHotkeyOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::session::macos_cua_hotkey(kiseki::platform::session::MacCuaHotkeyOptions{
                        .pid = options.pid,
                        .keys = options.keys,
                        .window_id = options.window_id,
                        .has_window_id = options.has_window_id,
                        .element_index = options.element_index,
                        .has_element_index = options.has_element_index,
                        .snapshot_id = options.snapshot_id,
                        .element_token = options.element_token,
                        .provider_json = options.provider_json,
                    }),
                    io);
            },
        .mac_background_drag =
            [](const MacBackgroundDragOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::session::macos_cua_drag(kiseki::platform::session::MacCuaDragOptions{
                        .pid = options.pid,
                        .window_id = options.window_id,
                        .has_window_id = options.has_window_id,
                        .from_x = options.from_x,
                        .from_y = options.from_y,
                        .to_x = options.to_x,
                        .to_y = options.to_y,
                        .duration_ms = options.duration_ms,
                        .steps = options.steps,
                        .button = options.button,
                        .modifiers = options.modifiers,
                        .provider_json = options.provider_json,
                    }),
                    io);
            },
        .mac_background_draw =
            [](const MacBackgroundDrawOptions &options, Io io) {
                try {
                    std::vector<kiseki::platform::session::MacCuaPoint> points;
                    std::vector<int> durations;
                    const auto file_points = read_mouse_points_file(options.path);
                    // time_ms offsets (all points or none) set each segment's duration: the time between its two points.
                    const bool timed = file_points.front().time_ms >= 0;
                    if (timed && options.has_duration_ms) {
                        throw std::runtime_error{"background cua draw: the point file's time_ms values set each segment's duration; omit --duration-ms"};
                    }
                    for (std::size_t index = 0; index < file_points.size(); ++index) {
                        const auto &point = file_points[index];
                        points.push_back(kiseki::platform::session::MacCuaPoint{
                            .x = static_cast<double>(point.x),
                            .y = static_cast<double>(point.y),
                        });
                        if (timed && index > 0) {
                            const auto delta = point.time_ms - file_points[index - 1].time_ms;
                            if (delta > std::numeric_limits<int>::max()) {
                                throw std::runtime_error{"background cua draw: segment " + std::to_string(index) + " lasts too long"};
                            }
                            durations.push_back(static_cast<int>(delta));
                        }
                    }
                    return print_operation_result(
                        kiseki::platform::session::macos_cua_draw(kiseki::platform::session::MacCuaDrawOptions{
                            .pid = options.pid,
                            .window_id = options.window_id,
                            .points = std::move(points),
                            .segment_durations_ms = std::move(durations),
                            .duration_ms = options.duration_ms,
                            .steps = options.steps,
                            .stroke_gap_ms = options.stroke_gap_ms,
                            .max_segments = options.max_segments,
                            .button = options.button,
                            .modifiers = options.modifiers,
                            .provider_json = options.provider_json,
                        }),
                        io);
                } catch (const std::exception &error) {
                    io.err << error.what() << '\n';
                    return 2;
                }
            },
        .mac_background_feedback_status =
            [](const MacBackgroundFeedbackStatusOptions &, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_feedback_state(), io);
            },
        .mac_background_feedback_enable =
            [](const MacBackgroundFeedbackEnableOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_feedback_enable(
                                                  kiseki::platform::session::MacCuaFeedbackEnableOptions{
                                                      .enabled = options.enabled,
                                                  }),
                                              io);
            },
        .mac_background_feedback_motion =
            [](const MacBackgroundFeedbackMotionOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_feedback_motion(
                                                  kiseki::platform::session::MacCuaFeedbackMotionOptions{
                                                      .has_start_handle = options.has_start_handle,
                                                      .start_handle = options.start_handle,
                                                      .has_end_handle = options.has_end_handle,
                                                      .end_handle = options.end_handle,
                                                      .has_arc_size = options.has_arc_size,
                                                      .arc_size = options.arc_size,
                                                      .has_arc_flow = options.has_arc_flow,
                                                      .arc_flow = options.arc_flow,
                                                      .has_spring = options.has_spring,
                                                      .spring = options.spring,
                                                      .has_glide_duration_ms = options.has_glide_duration_ms,
                                                      .glide_duration_ms = options.glide_duration_ms,
                                                      .has_dwell_after_click_ms = options.has_dwell_after_click_ms,
                                                      .dwell_after_click_ms = options.dwell_after_click_ms,
                                                      .has_idle_hide_ms = options.has_idle_hide_ms,
                                                      .idle_hide_ms = options.idle_hide_ms,
                                                      .style = options.style,
                                                      .timing = options.timing,
                                                      .has_turn_radius = options.has_turn_radius,
                                                      .turn_radius = options.turn_radius,
                                                      .effects = options.effects,
                                                  }),
                                              io);
            },
        .mac_background_feedback_style =
            [](const MacBackgroundFeedbackStyleOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_feedback_style(
                                                  kiseki::platform::session::MacCuaFeedbackStyleOptions{
                                                      .has_gradient_colors = options.has_gradient_colors,
                                                      .gradient_colors = options.gradient_colors,
                                                      .has_bloom_color = options.has_bloom_color,
                                                      .bloom_color = options.bloom_color,
                                                      .has_image_path = options.has_image_path,
                                                      .image_path = options.image_path,
                                                      .reset = options.reset,
                                                  }),
                                              io);
            },
        .mac_background_feedback_preset =
            [](const MacBackgroundFeedbackPresetOptions &options, Io io) {
                return print_operation_result(kiseki::platform::session::macos_cua_feedback_preset(
                                                  kiseki::platform::session::MacCuaFeedbackPresetOptions{
                                                      .name = options.name,
                                                  }),
                                              io);
            },
        .macos_screen_recording_permission =
            [](const MacPermissionOptions &options, Io io) {
                return print_permission_status(
                    kiseki::platform::permissions::macos_screen_recording_status(options.prompt, options.open_settings),
                    options.json, io);
            },
        .macos_accessibility_permission =
            [](const MacPermissionOptions &options, Io io) {
                return print_permission_status(
                    kiseki::platform::permissions::macos_accessibility_status(options.prompt, options.open_settings),
                    options.json, io);
            },
        .run_daemon =
            [](const DaemonOptions &options, const std::filesystem::path &config_path, Io io) {
                return kiseki::platform::notification::run_heartbeat_daemon(config_path, options.once, io.out, io.err);
            },
        .teach_record =
            [](const TeachRecordOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::teach::record_teaching_session(kiseki::platform::teach::RecordOptions{
                        .output_directory = options.output_directory,
                        .video_file = options.video_file,
                        .audio_file = options.audio_file,
                        .transcript_file = options.transcript_file,
                        .state_file = options.state_file,
                        .stop_file = options.stop_file,
                        .duration_ms = options.duration_ms,
                        .frame_interval_ms = options.frame_interval_ms,
                        .event_poll_ms = options.event_poll_ms,
                        .stop_timeout_ms = options.stop_timeout_ms,
                        .video_keyframe_interval_ms = options.video_keyframe_interval_ms,
                        .video_keyframe_max = options.video_keyframe_max,
                        .worker = options.worker,
                        .no_video_keyframes = options.no_video_keyframes,
                        .title = options.title,
                        .instruction_text = options.text,
                    }),
                    io);
            },
        .teach_annotate =
            [](const TeachAnnotateOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::teach::add_text_annotation(kiseki::platform::teach::AnnotateOptions{
                        .session_directory = options.session_directory,
                        .frame_index = options.frame_index,
                        .event_index = options.event_index,
                        .has_frame_index = options.has_frame_index,
                        .has_event_index = options.has_event_index,
                        .text = options.text,
                    }),
                    io);
            },
        .teach_transcribe =
            [](const TeachTranscribeOptions &options, Io io) {
                return print_operation_result(
                    kiseki::platform::teach::transcribe_audio(kiseki::platform::teach::TranscribeOptions{
                        .audio_file = options.audio_file,
                        .output_path = options.output_path,
                        .model_path = options.model_path,
                        .script_path = options.script_path,
                        .model_id = options.model_id,
                        .language = options.language,
                        .device = options.device,
                        .compute_type = options.compute_type,
                    }),
                    io);
            },
    };
}

std::filesystem::path resolve_config_path(std::filesystem::path override_path) {
    if (!override_path.empty()) {
        return override_path;
    }

    return default_config_path(current_environment(), current_platform());
}

int run(
    const std::vector<std::string>& args,
    std::filesystem::path config_path,
    Io io,
    Dependencies dependencies) {
    std::filesystem::path config_path_override = std::move(config_path);
    const auto active_config_path = [&]() {
        return resolve_config_path(config_path_override);
    };
    const auto make_store = [&]() {
        return ConfigStore{active_config_path()};
    };
    int exit_code = 0;
    WebUiLaunchOptions webui_options{
        .host = "",
        .port = 0,
    };
    ScreenshotDesktopOptions desktop_options{
        .output_path = {},
    };
    ScreenshotBurstOptions burst_options{
        .output_directory = {},
        .prefix = "frame",
        .frames = 0,
        .fps = 0,
    };
    TargetListOptions target_list_options{
        .filter = {},
    };
    TargetInspectOptions target_inspect_options{
        .target = {},
    };
    ObserveUiOptions observe_ui_options{
        .target = {},
        .provider = "auto",
        .max_depth = 4,
        .max_elements = 256,
    };
    ScreenshotWindowOptions window_options{
        .target = {},
        .output_path = {},
    };
    ScreenshotBackgroundWindowOptions background_window_options{
        .target = {},
        .output_path = {},
    };
    ScreenshotWindowBurstOptions window_burst_options{
        .target = {},
        .output_directory = {},
        .prefix = "frame",
        .frames = 0,
        .fps = 0,
    };
    InputKeyOptions key_options{
        .key = "",
        .backend = "auto",
    };
    InputComboOptions combo_options{
        .keys = "",
        .backend = "auto",
    };
    InputTextOptions text_options{
        .text = "",
        .text_file = {},
    };
    InputMouseOptions mouse_options{
        .dx = 0,
        .dy = 0,
        .x = 0,
        .y = 0,
        .absolute = false,
        .backend = "auto",
        .click = "none",
    };
    InputDragOptions drag_options{
        .path = {},
        .backend = "auto",
        .step_delay_ms = 2,
        .start_hold_ms = 0,
        .end_hold_ms = 0,
    };
    BackgroundTextOptions background_text_options{
        .target = {},
        .text = "",
        .text_file = {},
    };
    BackgroundKeyOptions background_key_options{
        .target = {},
        .key = "",
    };
    BackgroundMouseOptions background_mouse_options{
        .target = {},
        .x = 0,
        .y = 0,
        .click = "none",
    };
    BackgroundDragOptions background_drag_options{
        .target = {},
        .path = {},
    };
    BackgroundDesktopStartOptions background_desktop_start_options{
        .display = ":99",
        .state_directory = {},
        .width = 1280,
        .height = 720,
        .depth = 24,
    };
    BackgroundDesktopStopOptions background_desktop_stop_options{
        .display = ":99",
        .state_directory = {},
    };
    BackgroundDesktopLaunchOptions background_desktop_launch_options{
        .display = ":99",
        .command = "",
    };
    BackgroundDesktopScreenshotOptions background_desktop_screenshot_options{
        .display = ":99",
        .output_path = {},
    };
    BackgroundDesktopTextOptions background_desktop_text_options{
        .display = ":99",
        .text = "",
        .text_file = {},
    };
    BackgroundDesktopKeyOptions background_desktop_key_options{
        .display = ":99",
        .key = "",
    };
    BackgroundDesktopMouseOptions background_desktop_mouse_options{
        .display = ":99",
        .x = 0,
        .y = 0,
        .click = "none",
    };
    BackgroundDesktopStatusOptions background_desktop_status_options{
        .display = ":99",
        .state_directory = {},
    };
    MacBackgroundStatusOptions mac_background_status_options{
        .prompt = false,
    };
    MacBackgroundLaunchOptions mac_background_launch_options{
        .bundle_id = "",
        .name = "",
        .urls = {},
        .new_instance = false,
        .arguments = {},
    };
    MacBackgroundWindowsOptions mac_background_windows_options{
        .pid = 0,
        .has_pid = false,
        .on_screen_only = false,
    };
    MacBackgroundStateOptions mac_background_state_options{
        .pid = 0,
        .window_id = 0,
        .output_path = {},
        .query = "",
    };
    MacBackgroundScreenshotOptions mac_background_screenshot_options{
        .window_id = 0,
        .output_path = {},
        .format = "",
    };
    MacBackgroundClickOptions mac_background_click_options{
        .pid = 0,
        .window_id = 0,
        .has_window_id = false,
        .element_index = 0,
        .has_element_index = false,
        .x = 0.0,
        .y = 0.0,
        .has_xy = false,
        .button = "left",
        .modifiers = {},
    };
    MacBackgroundTextOptions mac_background_text_options{
        .pid = 0,
        .text = "",
        .text_file = {},
        .window_id = 0,
        .has_window_id = false,
        .element_index = 0,
        .has_element_index = false,
    };
    MacBackgroundKeyOptions mac_background_key_options{
        .pid = 0,
        .key = "",
        .window_id = 0,
        .has_window_id = false,
        .element_index = 0,
        .has_element_index = false,
        .modifiers = {},
    };
    MacBackgroundHotkeyOptions mac_background_hotkey_options{
        .pid = 0,
        .keys = {},
        .window_id = 0,
        .has_window_id = false,
    };
    MacBackgroundDragOptions mac_background_drag_options{
        .pid = 0,
        .window_id = 0,
        .has_window_id = false,
        .from_x = 0.0,
        .from_y = 0.0,
        .to_x = 0.0,
        .to_y = 0.0,
        .duration_ms = 500,
        .steps = 20,
        .button = "left",
        .modifiers = {},
    };
    MacBackgroundDrawOptions mac_background_draw_options{
        .pid = 0,
        .window_id = 0,
        .path = {},
        .duration_ms = 120,
        .steps = 6,
        .stroke_gap_ms = 0,
        .max_segments = 96,
        .button = "left",
        .modifiers = {},
    };
    MacBackgroundFeedbackStatusOptions mac_background_feedback_status_options{};
    MacBackgroundFeedbackEnableOptions mac_background_feedback_enable_options{
        .enabled = true,
    };
    MacBackgroundFeedbackEnableOptions mac_background_feedback_disable_options{
        .enabled = false,
    };
    MacBackgroundFeedbackMotionOptions mac_background_feedback_motion_options{
        .has_start_handle = false,
        .start_handle = 0.0,
        .has_end_handle = false,
        .end_handle = 0.0,
        .has_arc_size = false,
        .arc_size = 0.0,
        .has_arc_flow = false,
        .arc_flow = 0.0,
        .has_spring = false,
        .spring = 0.0,
        .has_glide_duration_ms = false,
        .glide_duration_ms = 0.0,
        .has_dwell_after_click_ms = false,
        .dwell_after_click_ms = 0.0,
        .has_idle_hide_ms = false,
        .idle_hide_ms = 0.0,
    };
    MacBackgroundFeedbackStyleOptions mac_background_feedback_style_options{
        .reset = false,
        .has_gradient_colors = false,
        .gradient_colors = {},
        .has_bloom_color = false,
        .bloom_color = "",
        .has_image_path = false,
        .image_path = {},
    };
    MacBackgroundFeedbackPresetOptions mac_background_feedback_preset_options{
        .name = "natural",
    };
    MacPermissionOptions mac_screen_recording_options{
        .prompt = false,
        .open_settings = false,
    };
    MacPermissionOptions mac_accessibility_options{
        .prompt = false,
        .open_settings = false,
    };
    std::string mac_background_click_modifiers;
    std::string mac_background_key_modifiers;
    std::string mac_background_hotkey_keys;
    std::string mac_background_drag_modifiers;
    std::string mac_background_draw_modifiers;
    std::string mac_background_feedback_style_gradient_colors;
    std::vector<std::string> mac_background_feedback_motion_effects;
    int mac_background_state_max_elements = 0;
    int mac_background_state_max_depth = 0;
    int mac_background_state_timeout_ms = 0;
    int mac_background_state_max_image_dimension = 0;
    int mac_background_screenshot_quality = 0;
    int mac_background_screenshot_max_image_dimension = 0;
    int mac_background_text_delay_ms = 0;
    std::string mac_background_delivery_mode;
    DaemonOptions daemon_options{
        .once = false,
    };
    MacroOptions macro_options{
        .path = {},
    };
    TeachRecordOptions teach_record_options{
        .output_directory = {},
        .text_file = {},
        .video_file = {},
        .audio_file = {},
        .transcript_file = {},
        .state_file = {},
        .stop_file = {},
        .duration_ms = 0,
        .frame_interval_ms = 500,
        .event_poll_ms = 25,
        .stop_timeout_ms = 30000,
        .video_keyframe_interval_ms = 2000,
        .video_keyframe_max = 80,
        .worker = false,
        .no_video_keyframes = false,
        .title = "",
        .text = "",
    };
    TeachAnnotateOptions teach_annotate_options{
        .session_directory = {},
        .text_file = {},
        .frame_index = 0,
        .event_index = 0,
        .has_frame_index = false,
        .has_event_index = false,
        .text = "",
    };
    TeachTranscribeOptions teach_transcribe_options{
        .audio_file = {},
        .output_path = {},
        .model_path = "vendor/models/Systran/faster-whisper-large-v3",
        .script_path = {},
        .model_id = "Systran/faster-whisper-large-v3",
        .language = "",
        .device = "auto",
        .compute_type = "auto",
    };
    bool modes_json = false;

    CLI::App app{"Kiseki Input"};
    app.set_version_flag("--version", kiseki::core::version_text());
    app.add_option("--config", config_path_override, "Config file path");
    std::string driver_type_flag;
    std::string driver_arg_flag;
    auto *driver_type_option = app.add_option(
        "--driver-type", driver_type_flag,
        "Windows driver-level backend type: " + kiseki::platform::input::driver::type_choices());
    auto *driver_arg_option =
        app.add_option("--driver-arg", driver_arg_flag, "DD DLL path or MouClassInputInjection process id");
    bool driver_reverify_flag = false;
    app.add_flag("--driver-reverify", driver_reverify_flag,
                 "Re-run the driver delivery self-test and refresh the cached result");
    // Resolve driver settings from flags > KISEKI_DRIVER[_ARG] env > config, then hand the
    // result to the input layer. Called before any command that selects an input backend.
    // Records a resolution error (bad type name or argument) in driver_settings_error.
    std::string driver_settings_error;
    const auto apply_driver_settings = [&]() {
        namespace driver = kiseki::platform::input::driver;
        driver::SettingsLayers layers;
        if (driver_type_option->count() > 0)
            layers.cli_type = driver_type_flag;
        if (driver_arg_option->count() > 0)
            layers.cli_argument = driver_arg_flag;
        if (const char *env_type = std::getenv("KISEKI_DRIVER"))
            layers.env_type = env_type;
        if (const char *env_argument = std::getenv("KISEKI_DRIVER_ARG"))
            layers.env_argument = env_argument;
        const bool config_exists = std::filesystem::exists(active_config_path());
        const auto loaded = make_store().load_or_default();
        if (!loaded.ok)
            layers.config_error = loaded.error;
        else {
            layers.config_present = config_exists;
            layers.config_type = loaded.config.input.windows_driver;
            layers.config_argument = loaded.config.input.windows_driver_argument;
        }
        auto settings = driver::resolve_settings(layers);
        settings.reverify = driver_reverify_flag;
        // Persist the delivery verdict next to the config so the moving self-test runs once
        // per driver type / DLL / logon session instead of on every (single-shot) invocation.
        const auto directory = active_config_path().parent_path();
        const auto cache_file = (directory.empty() ? std::filesystem::path{"."} : directory) / "driver-verify.txt";
        settings.cache_path = cache_file.string();
        driver_settings_error = settings.error;
        kiseki::platform::input::set_driver_settings(settings);
    };
    // A bad --driver-type/--driver-arg is a usage error on every platform: reject it before
    // any input is sent, not only once the Windows driver backend is reached.
    const auto prepare_input_driver = [&]() {
        apply_driver_settings();
        if (!driver_settings_error.empty()) {
            io.err << driver_settings_error << '\n';
            exit_code = 2;
            return false;
        }
        return true;
    };
    app.require_subcommand(1);

    CLI::App* config = app.add_subcommand("config", "Configuration commands");
    config->require_subcommand(1);
    config->add_subcommand("path", "Print active config path")->callback([&]() {
        io.out << path_to_utf8(active_config_path()) << '\n';
    });
    config->add_subcommand("show", "Print active config as JSON")->callback([&]() {
        exit_code = show_config(active_config_path(), io);
    });
    config->add_subcommand("validate", "Validate active config")->callback([&]() {
        exit_code = validate_config_command(active_config_path(), io);
    });

    auto* config_ui = app.add_subcommand("config-ui", "Launch local configuration WebUI");
    config_ui->add_option("--host", webui_options.host, "Listen host (loopback only unless --allow-non-loopback is set)");
    auto* webui_port_opt = config_ui->add_option("--port", webui_options.port, "Listen port");
    config_ui->add_flag(
        "--allow-non-loopback",
        webui_options.allow_non_loopback,
        "Explicitly allow binding config-ui to a non-loopback network interface");
    config_ui->callback([&]() {
        const auto store = make_store();
        const auto loaded = store.load_or_default();
        if (!loaded.ok) {
            io.err << "config error: " << loaded.error << '\n';
            exit_code = 2;
            return;
        }

        if (webui_options.host.empty()) {
            webui_options.host = loaded.config.webui.host;
        }
        if (webui_port_opt->count() > 0 && webui_options.port == 0) {
            io.err << "config-ui --port must be between 1 and 65535\n";
            exit_code = 2;
            return;
        }
        if (webui_options.port == 0) {
            webui_options.port = loaded.config.webui.port;
        }
        if (!webui_options.allow_non_loopback && !kiseki::core::config::is_loopback_host(webui_options.host)) {
            io.err << "refusing to bind config-ui to non-loopback host '" << webui_options.host
                   << "' without explicit --allow-non-loopback\n";
            exit_code = 2;
            return;
        }

        if (!dependencies.launch_config_ui) {
            io.err << "config-ui launcher is not configured\n";
            exit_code = 2;
            return;
        }

        exit_code = dependencies.launch_config_ui(webui_options, store.path(), io);
    });

    auto* target = app.add_subcommand("target", "Target window commands");
    target->require_subcommand(1);
    auto* target_list = target->add_subcommand("list", "List target windows");
    add_target_options(target_list, target_list_options.filter);
    target_list->callback([&]() {
        if (!dependencies.list_targets) {
            io.err << "target list backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.list_targets(target_list_options, io);
    });
    auto* target_inspect = target->add_subcommand("inspect", "Inspect a selected target window and child receivers");
    add_target_options(target_inspect, target_inspect_options.target);
    target_inspect->callback([&]() {
        if (!dependencies.inspect_target) {
            io.err << "target inspect backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.inspect_target(target_inspect_options, io);
    });

    auto* observe = app.add_subcommand("observe", "Non-visual observation commands");
    observe->require_subcommand(1);
    auto* observe_ui = observe->add_subcommand("ui", "Read non-visual UI/window structure for a target");
    add_target_options(observe_ui, observe_ui_options.target);
    observe_ui->add_option("--provider", observe_ui_options.provider, "auto, window-tree, uia, or ax");
    observe_ui->add_option("--max-depth", observe_ui_options.max_depth, "Maximum UI tree depth for structured providers");
    observe_ui->add_option("--max-elements", observe_ui_options.max_elements, "Maximum UI elements to return before marking output truncated");
    observe_ui->callback([&]() {
        if (!dependencies.observe_ui) {
            io.err << "observe ui backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.observe_ui(observe_ui_options, io);
    });

    auto* screenshot = app.add_subcommand("screenshot", "Current-session and target screenshot commands");
    screenshot->require_subcommand(1);
    auto* screenshot_desktop = screenshot->add_subcommand("desktop", "Capture the current visible desktop to an image file");
    screenshot_desktop->add_option("-o,--output", desktop_options.output_path, "Output image path; .png writes PNG, .bmp writes BMP")->required();
    screenshot_desktop->add_flag("--json", desktop_options.json,
                                 "Return capture metadata and pixel-to-screen coordinates when available");
    screenshot_desktop->callback([&]() {
        if (!dependencies.capture_desktop) {
            io.err << "screenshot backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.capture_desktop(desktop_options, io);
    });

    auto* screenshot_burst = screenshot->add_subcommand("burst", "Capture a burst of current visible desktop BMP frames");
    screenshot_burst->add_option("-d,--directory", burst_options.output_directory, "Output directory");
    screenshot_burst->add_option("--prefix", burst_options.prefix, "Frame filename prefix");
    screenshot_burst->add_option("--frames", burst_options.frames, "Frame count");
    screenshot_burst->add_option("--fps", burst_options.fps, "Target frames per second");
    screenshot_burst->callback([&]() {
        if (!dependencies.capture_burst) {
            io.err << "screenshot backend is not configured\n";
            exit_code = 2;
            return;
        }
        const auto loaded = make_store().load_or_default();
        if (!loaded.ok) {
            io.err << "config error: " << loaded.error << '\n';
            exit_code = 2;
            return;
        }
        if (burst_options.output_directory.empty()) {
            burst_options.output_directory = loaded.config.screenshot.default_output_directory.empty()
                                                 ? std::filesystem::path{"."}
                                                 : std::filesystem::u8path(loaded.config.screenshot.default_output_directory);
        }
        if (burst_options.frames == 0) {
            burst_options.frames = loaded.config.screenshot.burst_frames;
        }
        if (burst_options.fps == 0) {
            burst_options.fps = loaded.config.screenshot.burst_fps;
        }
        exit_code = dependencies.capture_burst(burst_options, io);
    });

    auto* screenshot_window = screenshot->add_subcommand("window", "Capture a target window through the current-session screenshot path");
    add_target_options(screenshot_window, window_options.target);
    screenshot_window->add_option("-o,--output", window_options.output_path, "Output image path; .png writes PNG, .bmp writes BMP")->required();
    screenshot_window->add_flag("--json", window_options.json,
                                "Return capture metadata and pixel-to-screen coordinates when available");
    screenshot_window->callback([&]() {
        if (!dependencies.capture_window) {
            io.err << "window screenshot backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.capture_window(window_options, io);
    });

    auto* screenshot_background_window = screenshot->add_subcommand("background-window", "Capture a target window without activating it");
    screenshot_background_window->group("");
    add_target_options(screenshot_background_window, background_window_options.target);
    screenshot_background_window->add_option("-o,--output", background_window_options.output_path, "Output image path; .png writes PNG, .bmp writes BMP")->required();
    screenshot_background_window->add_flag("--json", background_window_options.json,
                                           "Return capture metadata and pixel-to-screen coordinates when available");
    screenshot_background_window->callback([&]() {
        if (!dependencies.capture_background_window) {
            io.err << "background window screenshot backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.capture_background_window(background_window_options, io);
    });

    auto* screenshot_window_burst = screenshot->add_subcommand("window-burst", "Capture a burst of target-window BMP frames through the current-session screenshot path");
    add_target_options(screenshot_window_burst, window_burst_options.target);
    screenshot_window_burst->add_option("-d,--directory", window_burst_options.output_directory, "Output directory");
    screenshot_window_burst->add_option("--prefix", window_burst_options.prefix, "Frame filename prefix");
    screenshot_window_burst->add_option("--frames", window_burst_options.frames, "Frame count");
    screenshot_window_burst->add_option("--fps", window_burst_options.fps, "Target frames per second");
    screenshot_window_burst->callback([&]() {
        if (!dependencies.capture_window_burst) {
            io.err << "window burst screenshot backend is not configured\n";
            exit_code = 2;
            return;
        }
        const auto loaded = make_store().load_or_default();
        if (!loaded.ok) {
            io.err << "config error: " << loaded.error << '\n';
            exit_code = 2;
            return;
        }
        if (window_burst_options.output_directory.empty()) {
            window_burst_options.output_directory = loaded.config.screenshot.default_output_directory.empty()
                                                       ? std::filesystem::path{"."}
                                                       : std::filesystem::u8path(loaded.config.screenshot.default_output_directory);
        }
        if (window_burst_options.frames == 0) {
            window_burst_options.frames = loaded.config.screenshot.burst_frames;
        }
        if (window_burst_options.fps == 0) {
            window_burst_options.fps = loaded.config.screenshot.burst_fps;
        }
        exit_code = dependencies.capture_window_burst(window_burst_options, io);
    });

    auto* input = app.add_subcommand("input", "Current-session keyboard and mouse input commands");
    input->require_subcommand(1);
    auto* input_key = input->add_subcommand("key", "Tap a key");
    input_key->add_option("--key", key_options.key, "Key name")->required();
    input_key->add_option("--backend", key_options.backend, "auto, driver, or system");
    input_key->add_option("--action", key_options.action, "tap, down, or up")
        ->check(CLI::IsMember({"tap", "down", "up"}));
    input_key->add_option("--hold-ms", key_options.hold_ms, "Key tap hold duration")->check(CLI::NonNegativeNumber);
    input_key->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!prepare_input_driver())
            return;
        if (!dependencies.input_key) {
            io.err << "input backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_key(key_options, io);
    });

    auto* input_combo = input->add_subcommand("combo", "Press a key combo such as win+r");
    input_combo->add_option("--keys", combo_options.keys, "Key combo joined by +")->required();
    input_combo->add_option("--backend", combo_options.backend, "auto, driver, or system");
    input_combo->add_option("--hold-ms", combo_options.hold_ms, "Chord hold duration")->check(CLI::NonNegativeNumber);
    input_combo->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!prepare_input_driver())
            return;
        if (!dependencies.input_combo) {
            io.err << "input backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_combo(combo_options, io);
    });

    auto* input_text = input->add_subcommand("text", "Type text");
    input_text->add_option("--text", text_options.text, "Text to type");
    input_text->add_option("--file", text_options.text_file, "UTF-8 text file to type");
    input_text->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!dependencies.input_text) {
            io.err << "input backend is not configured\n";
            exit_code = 2;
            return;
        }
        if (!text_options.text_file.empty()) {
            try {
                text_options.text = read_text_file(text_options.text_file);
            } catch (const std::exception& error) {
                io.err << error.what() << '\n';
                exit_code = 2;
                return;
            }
        }
        if (text_options.text.empty()) {
            io.err << "input text requires --text or --file\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_text(text_options, io);
    });

    auto* input_mouse = input->add_subcommand("mouse", "Move and optionally click the mouse");
    input_mouse->add_option("--dx", mouse_options.dx, "Relative X movement");
    input_mouse->add_option("--dy", mouse_options.dy, "Relative Y movement");
    auto* mouse_x = input_mouse->add_option("--x", mouse_options.x, "Absolute virtual-screen X position");
    auto* mouse_y = input_mouse->add_option("--y", mouse_options.y, "Absolute virtual-screen Y position");
    input_mouse->add_flag("--absolute", mouse_options.absolute, "Use --x/--y as absolute virtual-screen coordinates");
    input_mouse->add_option("--backend", mouse_options.backend, "auto, driver, or system");
    input_mouse->add_option("--click", mouse_options.click, "none, left, right, middle, left-down, left-up, right-down, right-up, middle-down, or middle-up");
    input_mouse->add_option("--click-count", mouse_options.click_count, "Number of clicks")->check(CLI::PositiveNumber);
    input_mouse->add_option("--click-interval-ms", mouse_options.click_interval_ms, "Delay between clicks")
        ->check(CLI::NonNegativeNumber);
    input_mouse->add_option("--hold-ms", mouse_options.hold_ms, "Hold each click")->check(CLI::NonNegativeNumber);
    input_mouse->add_option("--wheel", mouse_options.wheel, "Vertical wheel delta (positive up)");
    input_mouse->add_option("--hwheel", mouse_options.hwheel, "Horizontal wheel delta (positive right)");
    input_mouse->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!prepare_input_driver())
            return;
        if (!dependencies.input_mouse) {
            io.err << "input backend is not configured\n";
            exit_code = 2;
            return;
        }
        const bool has_x = mouse_x->count() > 0;
        const bool has_y = mouse_y->count() > 0;
        if (has_x != has_y) {
            io.err << "absolute mouse movement requires both --x and --y\n";
            exit_code = 2;
            return;
        }
        if (mouse_options.absolute && !(has_x && has_y)) {
            io.err << "absolute mouse movement requires both --x and --y\n";
            exit_code = 2;
            return;
        }
        if (has_x && has_y) {
            mouse_options.absolute = true;
        }
        exit_code = dependencies.input_mouse(mouse_options, io);
    });

    auto *input_drag = input->add_subcommand("drag", "Drag a mouse button through absolute points from a text file");
    input_drag->add_option("--file", drag_options.path, "Mouse path file: one 'x y [time_ms]' point per line")
        ->required();
    input_drag->add_option("--backend", drag_options.backend, "auto, driver, or system");
    input_drag->add_option("--step-delay-ms", drag_options.step_delay_ms, "Delay after each drag point in milliseconds");
    input_drag->add_option("--start-hold-ms", drag_options.start_hold_ms, "Delay after mouse down before movement starts");
    input_drag->add_option("--end-hold-ms", drag_options.end_hold_ms, "Delay before mouse up after the last point");
    input_drag->add_option("--button", drag_options.button, "left, right, middle, x1, or x2");
    input_drag->add_option("--modifiers", drag_options.modifiers, "Keys held during the drag, joined by +");
    input_drag->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!prepare_input_driver())
            return;
        if (!dependencies.input_drag) {
            io.err << "input drag backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_drag(drag_options, io);
    });

    auto* input_background_text = input->add_subcommand("background-text", "Send text to a target window without switching foreground");
    input_background_text->group("");
    add_target_options(input_background_text, background_text_options.target);
    input_background_text->add_option("--text", background_text_options.text, "Text to send");
    input_background_text->add_option("--file", background_text_options.text_file, "UTF-8 text file to send");
    input_background_text->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!dependencies.input_background_text) {
            io.err << "background text backend is not configured\n";
            exit_code = 2;
            return;
        }
        if (!background_text_options.text_file.empty()) {
            try {
                background_text_options.text = read_text_file(background_text_options.text_file);
            } catch (const std::exception& error) {
                io.err << error.what() << '\n';
                exit_code = 2;
                return;
            }
        }
        if (background_text_options.text.empty()) {
            io.err << "background window text requires --text or --file\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_background_text(background_text_options, io);
    });

    auto* input_background_key = input->add_subcommand("background-key", "Tap a key in a target window without switching foreground");
    input_background_key->group("");
    add_target_options(input_background_key, background_key_options.target);
    input_background_key->add_option("--key", background_key_options.key, "Key name")->required();
    input_background_key->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!dependencies.input_background_key) {
            io.err << "background key backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_background_key(background_key_options, io);
    });

    auto* input_background_mouse = input->add_subcommand("background-mouse", "Send a client-area mouse message to a target window");
    input_background_mouse->group("");
    add_target_options(input_background_mouse, background_mouse_options.target);
    input_background_mouse->add_option("--x", background_mouse_options.x, "Target client-area X coordinate")->required();
    input_background_mouse->add_option("--y", background_mouse_options.y, "Target client-area Y coordinate")->required();
    input_background_mouse->add_option("--click", background_mouse_options.click, "none, left, right, middle, left-down, left-up, right-down, right-up, middle-down, or middle-up");
    input_background_mouse->add_option("--held-buttons", background_mouse_options.held_buttons,
                                       "Explicit held buttons joined by + for separate invocations");
    input_background_mouse->add_option("--receiver-window-id", background_mouse_options.receiver_window_id,
                                       "Fixed recipient child window for a split drag");
    input_background_mouse->add_option("--click-count", background_mouse_options.click_count, "Number of clicks")
        ->check(CLI::PositiveNumber);
    input_background_mouse
        ->add_option("--click-interval-ms", background_mouse_options.click_interval_ms, "Delay between clicks")
        ->check(CLI::NonNegativeNumber);
    input_background_mouse->add_option("--hold-ms", background_mouse_options.hold_ms, "Hold each click")
        ->check(CLI::NonNegativeNumber);
    input_background_mouse->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!dependencies.input_background_mouse) {
            io.err << "background mouse backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_background_mouse(background_mouse_options, io);
    });

    auto* input_background_drag = input->add_subcommand("background-drag", "Drag the left mouse button through target client points without switching foreground");
    input_background_drag->group("");
    add_target_options(input_background_drag, background_drag_options.target);
    input_background_drag
        ->add_option("--file", background_drag_options.path,
                     "Target client path file: one 'x y [time_ms]' point per line")
        ->required();
    input_background_drag->add_option("--button", background_drag_options.button, "left, right, middle, x1, or x2");
    input_background_drag
        ->add_option("--step-delay-ms", background_drag_options.step_delay_ms, "Time between drag points")
        ->check(CLI::NonNegativeNumber);
    input_background_drag->add_option("--start-hold-ms", background_drag_options.start_hold_ms, "Hold before movement")
        ->check(CLI::NonNegativeNumber);
    input_background_drag->add_option("--end-hold-ms", background_drag_options.end_hold_ms, "Hold after movement")
        ->check(CLI::NonNegativeNumber);
    input_background_drag->callback([&]() {
        kiseki::platform::input::InputCancellationScope cancellation;
        if (!dependencies.input_background_drag) {
            io.err << "background drag backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.input_background_drag(background_drag_options, io);
    });

    auto* background_desktop = app.add_subcommand("background-desktop", "Run and operate an isolated Linux X11 background desktop");
    background_desktop->group("");
    background_desktop->require_subcommand(1);
    auto* background_desktop_start = background_desktop->add_subcommand("start", "Start an Xvfb background desktop");
    background_desktop_start->add_option("--display", background_desktop_start_options.display, "X11 display such as :99");
    background_desktop_start->add_option("--state-dir", background_desktop_start_options.state_directory, "Directory for background desktop state files");
    background_desktop_start->add_option("--width", background_desktop_start_options.width, "Screen width");
    background_desktop_start->add_option("--height", background_desktop_start_options.height, "Screen height");
    background_desktop_start->add_option("--depth", background_desktop_start_options.depth, "Screen depth");
    background_desktop_start->callback([&]() {
        if (!dependencies.background_desktop_start) {
            io.err << "background desktop start backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_start(background_desktop_start_options, io);
    });

    auto* background_desktop_stop = background_desktop->add_subcommand("stop", "Stop an Xvfb background desktop started by Kiseki");
    background_desktop_stop->add_option("--display", background_desktop_stop_options.display, "X11 display such as :99");
    background_desktop_stop->add_option("--state-dir", background_desktop_stop_options.state_directory, "Directory for background desktop state files");
    background_desktop_stop->callback([&]() {
        if (!dependencies.background_desktop_stop) {
            io.err << "background desktop stop backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_stop(background_desktop_stop_options, io);
    });

    auto* background_desktop_launch = background_desktop->add_subcommand("launch", "Launch a command inside the background desktop");
    background_desktop_launch->add_option("--display", background_desktop_launch_options.display, "X11 display such as :99");
    background_desktop_launch->add_option("--state-dir", background_desktop_launch_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_launch->add_option("--command", background_desktop_launch_options.command, "Shell command to launch")->required();
    background_desktop_launch->callback([&]() {
        if (!dependencies.background_desktop_launch) {
            io.err << "background desktop launch backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_launch(background_desktop_launch_options, io);
    });

    auto* background_desktop_status = background_desktop->add_subcommand("status", "Report whether the Kiseki-started Xvfb display is running (read-only)");
    background_desktop_status->add_option("--display", background_desktop_status_options.display, "X11 display such as :99");
    background_desktop_status->add_option("--state-dir", background_desktop_status_options.state_directory, "Directory for background desktop state files");
    background_desktop_status->add_flag("--json", background_desktop_status_options.json, "Print machine-readable status");
    background_desktop_status->callback([&]() {
        if (!dependencies.background_desktop_status) {
            io.err << "background desktop status backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_status(background_desktop_status_options, io);
    });

    auto* background_desktop_screenshot = background_desktop->add_subcommand("screenshot", "Capture the background desktop to an image file");
    background_desktop_screenshot->add_option("--display", background_desktop_screenshot_options.display, "X11 display such as :99");
    background_desktop_screenshot->add_option("--state-dir", background_desktop_screenshot_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_screenshot->add_option("-o,--output", background_desktop_screenshot_options.output_path, "Output image path; .png writes PNG, .bmp writes BMP")->required();
    background_desktop_screenshot->add_flag("--json", background_desktop_screenshot_options.json, "Return capture metadata and pixel coordinates");
    background_desktop_screenshot->callback([&]() {
        if (!dependencies.background_desktop_screenshot) {
            io.err << "background desktop screenshot backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_screenshot(background_desktop_screenshot_options, io);
    });

    auto* background_desktop_text = background_desktop->add_subcommand("text", "Type text into the background desktop");
    background_desktop_text->add_option("--display", background_desktop_text_options.display, "X11 display such as :99");
    background_desktop_text->add_option("--state-dir", background_desktop_text_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_text->add_option("--text", background_desktop_text_options.text, "Text to type");
    background_desktop_text->add_option("--file", background_desktop_text_options.text_file, "UTF-8 text file to type");
    background_desktop_text->callback([&]() {
        if (!dependencies.background_desktop_text) {
            io.err << "background desktop text backend is not configured\n";
            exit_code = 2;
            return;
        }
        if (!background_desktop_text_options.text_file.empty()) {
            try {
                background_desktop_text_options.text = read_text_file(background_desktop_text_options.text_file);
            } catch (const std::exception& error) {
                io.err << error.what() << '\n';
                exit_code = 2;
                return;
            }
        }
        if (background_desktop_text_options.text.empty()) {
            io.err << "background desktop text requires --text or --file\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_text(background_desktop_text_options, io);
    });

    auto* background_desktop_key = background_desktop->add_subcommand("key", "Tap a key in the background desktop");
    background_desktop_key->add_option("--display", background_desktop_key_options.display, "X11 display such as :99");
    background_desktop_key->add_option("--state-dir", background_desktop_key_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_key->add_option("--key", background_desktop_key_options.key, "Key name")->required();
    background_desktop_key->callback([&]() {
        if (!dependencies.background_desktop_key) {
            io.err << "background desktop key backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_key(background_desktop_key_options, io);
    });

    auto* background_desktop_mouse = background_desktop->add_subcommand("mouse", "Move and optionally click in the background desktop");
    background_desktop_mouse->add_option("--display", background_desktop_mouse_options.display, "X11 display such as :99");
    background_desktop_mouse->add_option("--state-dir", background_desktop_mouse_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_mouse->add_option("--x", background_desktop_mouse_options.x, "Background desktop X coordinate")->required();
    background_desktop_mouse->add_option("--y", background_desktop_mouse_options.y, "Background desktop Y coordinate")->required();
    background_desktop_mouse->add_option("--click", background_desktop_mouse_options.click, "none, left, right, middle, left-down, left-up, right-down, right-up, middle-down, or middle-up");
    background_desktop_mouse->callback([&]() {
        if (!dependencies.background_desktop_mouse) {
            io.err << "background desktop mouse backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.background_desktop_mouse(background_desktop_mouse_options, io);
    });

    auto* background = app.add_subcommand("background", "Background, isolated-session, and target-routed operation commands");
    background->require_subcommand(1);
    auto* background_window = background->add_subcommand("window", "Selected-window background screenshots and message/API helpers");
    background_window->require_subcommand(1);
    auto* background_window_screenshot_help = background_window->add_subcommand("screenshot", "Capture a target window without activating it");
    add_target_options(background_window_screenshot_help, background_window_options.target);
    background_window_screenshot_help->add_option("-o,--output", background_window_options.output_path, "Output image path; .png writes PNG, .bmp writes BMP")->required();
    background_window_screenshot_help->add_flag("--json", background_window_options.json, "Return capture metadata");
    auto* background_window_capture_help = background_window->add_subcommand("capture", "Capture a target window without activating it");
    add_target_options(background_window_capture_help, background_window_options.target);
    background_window_capture_help->add_option("-o,--output", background_window_options.output_path, "Output image path; .png writes PNG, .bmp writes BMP")->required();
    auto* background_window_text_help = background_window->add_subcommand("text", "Send text to a target window without switching foreground");
    add_target_options(background_window_text_help, background_text_options.target);
    background_window_text_help->add_option("--text", background_text_options.text, "Text to send");
    background_window_text_help->add_option("--file", background_text_options.text_file, "UTF-8 text file to send");
    auto* background_window_key_help = background_window->add_subcommand("key", "Tap a key in a target window without switching foreground");
    add_target_options(background_window_key_help, background_key_options.target);
    background_window_key_help->add_option("--key", background_key_options.key, "Key name")->required();
    auto* background_window_mouse_help = background_window->add_subcommand("mouse", "Send a client-area mouse message to a target window");
    add_target_options(background_window_mouse_help, background_mouse_options.target);
    background_window_mouse_help->add_option("--x", background_mouse_options.x, "Target client-area X coordinate")->required();
    background_window_mouse_help->add_option("--y", background_mouse_options.y, "Target client-area Y coordinate")->required();
    background_window_mouse_help->add_option("--click", background_mouse_options.click, "none, left, right, middle, left-down, left-up, right-down, right-up, middle-down, or middle-up");
    background_window_mouse_help->add_option("--held-buttons", background_mouse_options.held_buttons,
                                             "Explicit held buttons joined by + for separate invocations");
    background_window_mouse_help->add_option("--receiver-window-id", background_mouse_options.receiver_window_id,
                                             "Fixed recipient child window for a split drag");
    background_window_mouse_help->add_option("--click-count", background_mouse_options.click_count, "Number of clicks")
        ->check(CLI::PositiveNumber);
    background_window_mouse_help
        ->add_option("--click-interval-ms", background_mouse_options.click_interval_ms, "Delay between clicks")
        ->check(CLI::NonNegativeNumber);
    background_window_mouse_help->add_option("--hold-ms", background_mouse_options.hold_ms, "Hold each click")
        ->check(CLI::NonNegativeNumber);
    auto* background_window_drag_help = background_window->add_subcommand("drag", "Drag through target client points without switching foreground");
    add_target_options(background_window_drag_help, background_drag_options.target);
    background_window_drag_help
        ->add_option("--file", background_drag_options.path,
                     "Target client path file: one 'x y [time_ms]' point per line")
        ->required();
    background_window_drag_help->add_option("--button", background_drag_options.button,
                                            "left, right, middle, x1, or x2");
    background_window_drag_help
        ->add_option("--step-delay-ms", background_drag_options.step_delay_ms, "Time between drag points")
        ->check(CLI::NonNegativeNumber);
    background_window_drag_help
        ->add_option("--start-hold-ms", background_drag_options.start_hold_ms, "Hold before movement")
        ->check(CLI::NonNegativeNumber);
    background_window_drag_help->add_option("--end-hold-ms", background_drag_options.end_hold_ms, "Hold after movement")
        ->check(CLI::NonNegativeNumber);

    auto* background_desktop_alias = background->add_subcommand("desktop", "Isolated Linux X11 background desktop operations");
    background_desktop_alias->require_subcommand(1);
    auto* background_desktop_start_help = background_desktop_alias->add_subcommand("start", "Start an Xvfb background desktop");
    background_desktop_start_help->add_option("--display", background_desktop_start_options.display, "X11 display such as :99");
    background_desktop_start_help->add_option("--state-dir", background_desktop_start_options.state_directory, "Directory for background desktop state files");
    background_desktop_start_help->add_option("--width", background_desktop_start_options.width, "Screen width");
    background_desktop_start_help->add_option("--height", background_desktop_start_options.height, "Screen height");
    background_desktop_start_help->add_option("--depth", background_desktop_start_options.depth, "Screen depth");
    auto* background_desktop_stop_help = background_desktop_alias->add_subcommand("stop", "Stop an Xvfb background desktop started by Kiseki");
    background_desktop_stop_help->add_option("--display", background_desktop_stop_options.display, "X11 display such as :99");
    background_desktop_stop_help->add_option("--state-dir", background_desktop_stop_options.state_directory, "Directory for background desktop state files");
    auto* background_desktop_launch_help = background_desktop_alias->add_subcommand("launch", "Launch a command inside the background desktop");
    background_desktop_launch_help->add_option("--display", background_desktop_launch_options.display, "X11 display such as :99");
    background_desktop_launch_help->add_option("--state-dir", background_desktop_launch_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_launch_help->add_option("--command", background_desktop_launch_options.command, "Shell command to launch")->required();
    auto* background_desktop_status_help = background_desktop_alias->add_subcommand("status", "Report whether the Kiseki-started Xvfb display is running (read-only)");
    background_desktop_status_help->add_option("--display", background_desktop_status_options.display, "X11 display such as :99");
    background_desktop_status_help->add_option("--state-dir", background_desktop_status_options.state_directory, "Directory for background desktop state files");
    background_desktop_status_help->add_flag("--json", background_desktop_status_options.json, "Print machine-readable status");
    auto* background_desktop_screenshot_help = background_desktop_alias->add_subcommand("screenshot", "Capture the background desktop to an image file");
    background_desktop_screenshot_help->add_option("--display", background_desktop_screenshot_options.display, "X11 display such as :99");
    background_desktop_screenshot_help->add_option("--state-dir", background_desktop_screenshot_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_screenshot_help->add_option("-o,--output", background_desktop_screenshot_options.output_path, "Output image path; .png writes PNG, .bmp writes BMP")->required();
    background_desktop_screenshot_help->add_flag("--json", background_desktop_screenshot_options.json, "Return capture metadata and pixel coordinates");
    auto* background_desktop_text_help = background_desktop_alias->add_subcommand("text", "Type text into the background desktop");
    background_desktop_text_help->add_option("--display", background_desktop_text_options.display, "X11 display such as :99");
    background_desktop_text_help->add_option("--state-dir", background_desktop_text_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_text_help->add_option("--text", background_desktop_text_options.text, "Text to type");
    background_desktop_text_help->add_option("--file", background_desktop_text_options.text_file, "UTF-8 text file to type");
    auto* background_desktop_key_help = background_desktop_alias->add_subcommand("key", "Tap a key in the background desktop");
    background_desktop_key_help->add_option("--display", background_desktop_key_options.display, "X11 display such as :99");
    background_desktop_key_help->add_option("--state-dir", background_desktop_key_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_key_help->add_option("--key", background_desktop_key_options.key, "Key name")->required();
    auto* background_desktop_mouse_help = background_desktop_alias->add_subcommand("mouse", "Move and optionally click in the background desktop");
    background_desktop_mouse_help->add_option("--display", background_desktop_mouse_options.display, "X11 display such as :99");
    background_desktop_mouse_help->add_option("--state-dir", background_desktop_mouse_options.state_directory, "Xvfb state and Xauthority directory");
    background_desktop_mouse_help->add_option("--x", background_desktop_mouse_options.x, "Background desktop X coordinate")->required();
    background_desktop_mouse_help->add_option("--y", background_desktop_mouse_options.y, "Background desktop Y coordinate")->required();
    background_desktop_mouse_help->add_option("--click", background_desktop_mouse_options.click, "none, left, right, middle, left-down, left-up, right-down, right-up, middle-down, or middle-up");

    // One command tree owns both help and dispatch, including global-option forms.
    auto add_cua_operation_commands = [&](CLI::App* parent) {
        auto* status = parent->add_subcommand("status", "Check Cua Driver permissions and availability (read-only)");
        status->add_flag("--prompt", mac_background_status_options.prompt, "macOS: request missing Accessibility and Screen Recording permissions");
        status->callback([&]() {
            if (!dependencies.mac_background_status) {
                io.err << "background cua status backend is not configured\n";
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_status(mac_background_status_options, io);
        });

        auto* launch = parent->add_subcommand("launch", "Launch an app through Cua Driver (a workflow start: installs or updates the Driver when due)");
        launch->add_option("--bundle-id", mac_background_launch_options.bundle_id, "macOS bundle id, such as com.apple.Safari (Windows: an AUMID)");
        launch->add_option("--name", mac_background_launch_options.name, "Application display name");
        launch->add_option("--launch-path", mac_background_launch_options.launch_path, "Exact launch path from list_apps (a .app bundle path on macOS, a native path on Windows/Linux)");
        launch->add_option("--aumid", mac_background_launch_options.aumid, "Windows: AUMID of a packaged app");
        launch->add_option("--path", mac_background_launch_options.path, "Windows: full path to an executable");
        launch->add_option("--url", mac_background_launch_options.urls, "URL or file path to hand to the app; repeat for multiple values");
        launch->add_flag("--new-instance", mac_background_launch_options.new_instance, "Ask for a new app instance (macOS; a no-op on Windows; unsupported on Linux)");
        launch->add_option("--arg", mac_background_launch_options.arguments, "Additional argv entry for the launched process; repeat for multiple values");
        launch->callback([&]() {
            if (!dependencies.mac_background_launch) {
                io.err << "background cua launch backend is not configured\n";
                exit_code = 2;
                return;
            }
            const auto& launch_options = mac_background_launch_options;
            if (launch_options.bundle_id.empty() && launch_options.name.empty() && launch_options.launch_path.empty() &&
                launch_options.aumid.empty() && launch_options.path.empty()) {
                io.err << "background cua launch requires --bundle-id, --name, --launch-path, --aumid, or --path\n";
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_launch(mac_background_launch_options, io);
        });

        auto* windows = parent->add_subcommand("windows", "List Cua Driver target windows (a workflow start: installs or updates the Driver when due)");
        auto* windows_pid = windows->add_option("--pid", mac_background_windows_options.pid, "Restrict windows to a process id");
        windows->add_option("--app", mac_background_windows_options.app, "Only windows of apps whose name contains this text, or whose bundle id equals it");
        windows->add_flag("--on-screen-only", mac_background_windows_options.on_screen_only, "Drop off-screen, minimized, or off-Space windows");
        windows->callback([&, windows_pid]() {
            if (!dependencies.mac_background_windows) {
                io.err << "background cua windows backend is not configured\n";
                exit_code = 2;
                return;
            }
            mac_background_windows_options.has_pid = windows_pid->count() > 0;
            exit_code = dependencies.mac_background_windows(mac_background_windows_options, io);
        });

        auto* state = parent->add_subcommand("state", "Read a window's element tree (snapshot); with --output also its screenshot");
        state->add_option("--provider-json", mac_background_state_options.provider_json, "Additional provider JSON fields; explicit target/action fields cannot be overwritten");
        state->add_option("--pid", mac_background_state_options.pid, "Target process id")->required();
        state->add_option("--window-id", mac_background_state_options.window_id, "Target Cua Driver window id")->required();
        state->add_option("-o,--output", mac_background_state_options.output_path, "Screenshot file (.png, or .jpg where the Driver offers JPEG); without it the read takes no screenshot");
        state->add_option("--query", mac_background_state_options.query, "Case-insensitive filter: matching rows plus their ancestors, original indices kept");
        auto* state_max_elements = state->add_option("--max-elements", mac_background_state_max_elements, "Override the configured Driver element budget");
        auto* state_max_depth = state->add_option("--max-depth", mac_background_state_max_depth, "Depth limit of the tree walk");
        auto* state_timeout = state->add_option("--timeout-ms", mac_background_state_timeout_ms, "Override the configured Driver tree-walk budget in milliseconds");
        auto* state_image = state->add_option("--max-image-dimension", mac_background_state_max_image_dimension, "Screenshot long-edge limit in pixels; 0 = native resolution (default: the Driver's configured cap)");
        state->add_option("--tree-format", mac_background_state_options.tree_format, "markdown (Driver default), elements (per-row element_token and frame) or both");
        state->add_option("--since", mac_background_state_options.since, "snapshot_id (or latest) of an earlier read of this window: return only what changed");
        state->add_flag("--full-output", mac_background_state_options.full_output, "Both tree formats, all metadata and the platform's own walk limits");
        state->add_flag("--no-tree", mac_background_state_options.no_tree, "Screenshot only (needs --output). Check invalidated_snapshot_ids before reusing tokens.");
        state->add_flag("--verbose", mac_background_state_options.verbose, "Include the Driver's _note and capability report");
        state->callback([&, state_max_elements, state_max_depth, state_timeout, state_image]() {
            if (!dependencies.mac_background_state) {
                io.err << "background cua state backend is not configured\n";
                exit_code = 2;
                return;
            }
            auto& state_options = mac_background_state_options;
            if (state_max_elements->count() > 0) state_options.max_elements = mac_background_state_max_elements;
            if (state_max_depth->count() > 0) state_options.max_depth = mac_background_state_max_depth;
            if (state_timeout->count() > 0) state_options.timeout_ms = mac_background_state_timeout_ms;
            if (state_image->count() > 0) state_options.max_image_dimension = mac_background_state_max_image_dimension;
            exit_code = dependencies.mac_background_state(state_options, io);
        });

        auto* screenshot = parent->add_subcommand("screenshot", "Capture a target window's image without walking its tree");
        screenshot->add_option("--window-id", mac_background_screenshot_options.window_id, "Target Cua Driver window id")->required();
        screenshot->add_option("--pid", mac_background_screenshot_options.pid, "Target process id; skips a list_windows lookup");
        screenshot->add_option("-o,--output", mac_background_screenshot_options.output_path, "Output image path")->required();
        screenshot->add_option("--format", mac_background_screenshot_options.format, "png or jpeg (default from the --output extension); JPEG needs the Driver's screenshot_format (macOS 0.49.9)");
        auto* screenshot_quality = screenshot->add_option("--quality", mac_background_screenshot_quality, "JPEG quality (screenshot_quality)");
        auto* screenshot_image = screenshot->add_option("--max-image-dimension", mac_background_screenshot_max_image_dimension, "Long-edge limit in pixels; 0 = native resolution (default: the Driver's configured cap)");
        screenshot->callback([&, screenshot_quality, screenshot_image]() {
            if (!dependencies.mac_background_screenshot) {
                io.err << "background cua screenshot backend is not configured\n";
                exit_code = 2;
                return;
            }
            if (screenshot_quality->count() > 0) mac_background_screenshot_options.quality = mac_background_screenshot_quality;
            if (screenshot_image->count() > 0) mac_background_screenshot_options.max_image_dimension = mac_background_screenshot_max_image_dimension;
            exit_code = dependencies.mac_background_screenshot(mac_background_screenshot_options, io);
        });

        const std::string delivery_help = "background (Driver default) or foreground; never changed by Kiseki";
        const std::string index_help = "Row [N] of a state read; needs that read's --snapshot-id (sent as element_token SNAPSHOT:N)";
        const std::string snapshot_help = "snapshot_id of the state read the --element-index came from";
        const std::string token_help = "element_token from state: <snapshot_id>:<index>";

        auto* click = parent->add_subcommand("click", "Click a target by element token or window-local screenshot pixels");
        click->add_option("--provider-json", mac_background_click_options.provider_json, "Additional provider JSON fields; explicit target/action fields cannot be overwritten");
        click->add_option("--delivery-mode", mac_background_delivery_mode, delivery_help);
        click->add_option("--pid", mac_background_click_options.pid, "Target process id")->required();
        auto* click_window = click->add_option("--window-id", mac_background_click_options.window_id, "Target Cua Driver window id");
        auto* click_element = click->add_option("--element-index", mac_background_click_options.element_index, index_help);
        click->add_option("--snapshot-id", mac_background_click_options.snapshot_id, snapshot_help);
        click->add_option("--element-token", mac_background_click_options.element_token, token_help);
        auto* click_x = click->add_option("--x", mac_background_click_options.x, "Window-local screenshot pixel X");
        auto* click_y = click->add_option("--y", mac_background_click_options.y, "Window-local screenshot pixel Y");
        click->add_option("--button", mac_background_click_options.button, "left, right, or double");
        click->add_option("--modifiers", mac_background_click_modifiers, "Comma or plus separated modifier keys");
        click->callback([&, click_window, click_element, click_x, click_y]() {
            if (!dependencies.mac_background_click) {
                io.err << "background cua click backend is not configured\n";
                exit_code = 2;
                return;
            }
            auto& click_options = mac_background_click_options;
            const bool has_x = click_x->count() > 0;
            const bool has_y = click_y->count() > 0;
            click_options.has_window_id = click_window->count() > 0;
            click_options.has_element_index = click_element->count() > 0;
            click_options.has_xy = has_x && has_y;
            click_options.modifiers = split_delimited_values(mac_background_click_modifiers);
            if (has_x != has_y) {
                io.err << "background cua click requires both --x and --y\n";
                exit_code = 2;
                return;
            }
            if ((click_options.has_element_index || !click_options.element_token.empty()) == click_options.has_xy) {
                io.err << "background cua click requires either --element-token (or --element-index with --snapshot-id) or both --x and --y\n";
                exit_code = 2;
                return;
            }
            if (click_options.has_element_index && click_options.snapshot_id.empty()) {
                io.err << "background cua click --element-index needs the --snapshot-id of its state read\n";
                exit_code = 2;
                return;
            }
            if (!add_delivery_mode(click_options.provider_json, mac_background_delivery_mode, io, "click")) {
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_click(click_options, io);
        });

        auto* text = parent->add_subcommand("text", "Type text into a target");
        text->add_option("--provider-json", mac_background_text_options.provider_json, "Additional provider JSON fields; explicit target/action fields cannot be overwritten");
        text->add_option("--delivery-mode", mac_background_delivery_mode, delivery_help);
        text->add_option("--pid", mac_background_text_options.pid, "Target process id")->required();
        text->add_option("--text", mac_background_text_options.text, "Text to type");
        text->add_option("--file", mac_background_text_options.text_file, "UTF-8 text file to type");
        auto* text_window = text->add_option("--window-id", mac_background_text_options.window_id, "Target Cua Driver window id");
        auto* text_element = text->add_option("--element-index", mac_background_text_options.element_index, index_help);
        text->add_option("--snapshot-id", mac_background_text_options.snapshot_id, snapshot_help);
        text->add_option("--element-token", mac_background_text_options.element_token, token_help);
        auto* text_delay = text->add_option("--delay-ms", mac_background_text_delay_ms, "Milliseconds between characters (0-200); omitted = the Driver's default pacing");
        text->callback([&, text_window, text_element, text_delay]() {
            if (!dependencies.mac_background_text) {
                io.err << "background cua text backend is not configured\n";
                exit_code = 2;
                return;
            }
            auto& text_options = mac_background_text_options;
            if (!text_options.text_file.empty()) {
                try {
                    text_options.text = read_text_file(text_options.text_file);
                } catch (const std::exception& error) {
                    io.err << error.what() << '\n';
                    exit_code = 2;
                    return;
                }
            }
            if (text_options.text.empty()) {
                io.err << "background cua text requires --text or --file\n";
                exit_code = 2;
                return;
            }
            text_options.has_window_id = text_window->count() > 0;
            text_options.has_element_index = text_element->count() > 0;
            if (text_delay->count() > 0) text_options.delay_ms = mac_background_text_delay_ms;
            if (text_options.has_element_index && text_options.snapshot_id.empty()) {
                io.err << "background cua text --element-index needs the --snapshot-id of its state read\n";
                exit_code = 2;
                return;
            }
            if (!add_delivery_mode(text_options.provider_json, mac_background_delivery_mode, io, "text")) {
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_text(text_options, io);
        });

        auto* key = parent->add_subcommand("key", "Press a key in a target");
        key->add_option("--provider-json", mac_background_key_options.provider_json, "Additional provider JSON fields; explicit target/action fields cannot be overwritten");
        key->add_option("--delivery-mode", mac_background_delivery_mode, delivery_help);
        key->add_option("--pid", mac_background_key_options.pid, "Target process id")->required();
        key->add_option("--key", mac_background_key_options.key, "Key name")->required();
        auto* key_window = key->add_option("--window-id", mac_background_key_options.window_id, "Target Cua Driver window id");
        auto* key_element = key->add_option("--element-index", mac_background_key_options.element_index, index_help);
        key->add_option("--snapshot-id", mac_background_key_options.snapshot_id, snapshot_help);
        key->add_option("--element-token", mac_background_key_options.element_token, token_help);
        key->add_option("--modifiers", mac_background_key_modifiers, "Comma or plus separated modifier keys");
        key->callback([&, key_window, key_element]() {
            if (!dependencies.mac_background_key) {
                io.err << "background cua key backend is not configured\n";
                exit_code = 2;
                return;
            }
            auto& key_options = mac_background_key_options;
            key_options.has_window_id = key_window->count() > 0;
            key_options.has_element_index = key_element->count() > 0;
            key_options.modifiers = split_delimited_values(mac_background_key_modifiers);
            if (key_options.has_element_index && key_options.snapshot_id.empty()) {
                io.err << "background cua key --element-index needs the --snapshot-id of its state read\n";
                exit_code = 2;
                return;
            }
            if (!add_delivery_mode(key_options.provider_json, mac_background_delivery_mode, io, "key")) {
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_key(key_options, io);
        });

        auto* hotkey = parent->add_subcommand("hotkey", "Press a key combination in a target");
        hotkey->add_option("--provider-json", mac_background_hotkey_options.provider_json, "Additional provider JSON fields; explicit target/action fields cannot be overwritten");
        hotkey->add_option("--delivery-mode", mac_background_delivery_mode, delivery_help);
        hotkey->add_option("--pid", mac_background_hotkey_options.pid, "Target process id")->required();
        hotkey->add_option("--keys", mac_background_hotkey_keys, "Comma or plus separated key combo, such as cmd+c")->required();
        auto* hotkey_window = hotkey->add_option("--window-id", mac_background_hotkey_options.window_id, "Target Cua Driver window id");
        auto* hotkey_element = hotkey->add_option("--element-index", mac_background_hotkey_options.element_index, index_help);
        hotkey->add_option("--snapshot-id", mac_background_hotkey_options.snapshot_id, snapshot_help);
        hotkey->add_option("--element-token", mac_background_hotkey_options.element_token, token_help);
        hotkey->callback([&, hotkey_window, hotkey_element]() {
            if (!dependencies.mac_background_hotkey) {
                io.err << "background cua hotkey backend is not configured\n";
                exit_code = 2;
                return;
            }
            auto& hotkey_options = mac_background_hotkey_options;
            hotkey_options.keys = split_delimited_values(mac_background_hotkey_keys);
            hotkey_options.has_window_id = hotkey_window->count() > 0;
            hotkey_options.has_element_index = hotkey_element->count() > 0;
            if (hotkey_options.keys.size() < 2) {
                io.err << "background cua hotkey requires at least two keys in --keys\n";
                exit_code = 2;
                return;
            }
            if (hotkey_options.has_element_index && hotkey_options.snapshot_id.empty()) {
                io.err << "background cua hotkey --element-index needs the --snapshot-id of its state read\n";
                exit_code = 2;
                return;
            }
            if (!add_delivery_mode(hotkey_options.provider_json, mac_background_delivery_mode, io, "hotkey")) {
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_hotkey(hotkey_options, io);
        });

        auto* drag = parent->add_subcommand("drag", "Drag inside a target window (one press, move, release)");
        drag->add_option("--provider-json", mac_background_drag_options.provider_json, "Additional provider JSON fields; explicit target/action fields cannot be overwritten");
        drag->add_option("--delivery-mode", mac_background_delivery_mode, delivery_help);
        drag->add_option("--pid", mac_background_drag_options.pid, "Target process id")->required();
        auto* drag_window = drag->add_option("--window-id", mac_background_drag_options.window_id, "Target Cua Driver window id");
        drag->add_option("--from-x", mac_background_drag_options.from_x, "Drag start X")->required();
        drag->add_option("--from-y", mac_background_drag_options.from_y, "Drag start Y")->required();
        drag->add_option("--to-x", mac_background_drag_options.to_x, "Drag end X")->required();
        drag->add_option("--to-y", mac_background_drag_options.to_y, "Drag end Y")->required();
        drag->add_option("--duration-ms", mac_background_drag_options.duration_ms, "Drag duration in milliseconds");
        drag->add_option("--steps", mac_background_drag_options.steps, "Number of drag interpolation steps");
        drag->add_option("--button", mac_background_drag_options.button, "left, right, or middle");
        drag->add_option("--modifiers", mac_background_drag_modifiers, "Comma or plus separated modifier keys");
        drag->callback([&, drag_window]() {
            if (!dependencies.mac_background_drag) {
                io.err << "background cua drag backend is not configured\n";
                exit_code = 2;
                return;
            }
            mac_background_drag_options.has_window_id = drag_window->count() > 0;
            mac_background_drag_options.modifiers = split_delimited_values(mac_background_drag_modifiers);
            if (!add_delivery_mode(mac_background_drag_options.provider_json, mac_background_delivery_mode, io, "drag")) {
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_drag(mac_background_drag_options, io);
        });

        auto* draw = parent->add_subcommand("draw", "Draw a point path as consecutive drags (each segment is its own press-drag-release)");
        draw->add_option("--provider-json", mac_background_draw_options.provider_json, "Additional provider JSON fields for every segment's drag; explicit fields cannot be overwritten");
        draw->add_option("--delivery-mode", mac_background_delivery_mode, delivery_help);
        draw->add_option("--pid", mac_background_draw_options.pid, "Target process id")->required();
        draw->add_option("--window-id", mac_background_draw_options.window_id, "Target Cua Driver window id")->required();
        draw->add_option("--file", mac_background_draw_options.path,
                "Point file: one 'x y [time_ms]' per line; with time_ms each segment lasts the time between its two points")
            ->required();
        auto* draw_duration = draw->add_option("--duration-ms", mac_background_draw_options.duration_ms, "Duration of each segment when the file has no time_ms");
        draw->add_option("--steps", mac_background_draw_options.steps, "Interpolation steps for each segment");
        draw->add_option("--stroke-gap-ms", mac_background_draw_options.stroke_gap_ms, "Pause between segments in milliseconds");
        draw->add_option("--max-segments", mac_background_draw_options.max_segments, "Maximum segments accepted from the point file");
        draw->add_option("--button", mac_background_draw_options.button, "left, right, or middle");
        draw->add_option("--modifiers", mac_background_draw_modifiers, "Comma or plus separated modifier keys");
        draw->callback([&, draw_duration]() {
            if (!dependencies.mac_background_draw) {
                io.err << "background cua draw backend is not configured\n";
                exit_code = 2;
                return;
            }
            mac_background_draw_options.modifiers = split_delimited_values(mac_background_draw_modifiers);
            mac_background_draw_options.has_duration_ms = draw_duration->count() > 0;
            if (!add_delivery_mode(mac_background_draw_options.provider_json, mac_background_delivery_mode, io, "draw")) {
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_draw(mac_background_draw_options, io);
        });

        auto* feedback = parent->add_subcommand("feedback", "Cua Driver visual agent-cursor feedback (an overlay, not the system pointer)");
        feedback->require_subcommand(1);
        auto* feedback_status = feedback->add_subcommand("status", "Print the session's agent-cursor state");
        feedback_status->callback([&]() {
            if (!dependencies.mac_background_feedback_status) {
                io.err << "background cua feedback status backend is not configured\n";
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_feedback_status(mac_background_feedback_status_options, io);
        });
        auto* feedback_enable = feedback->add_subcommand("enable", "Show the session's agent cursor (--enabled false hides it)");
        feedback_enable->add_option("--enabled", mac_background_feedback_enable_options.enabled, "true (default) shows the overlay cursor, false hides it");
        auto* feedback_disable = feedback->add_subcommand("disable", "Hide the session's agent cursor");
        {
            for (auto [command, enable_options] : {std::pair{feedback_enable, &mac_background_feedback_enable_options},
                     std::pair{feedback_disable, &mac_background_feedback_disable_options}}) {
                command->callback([&, enable_options]() {
                    if (!dependencies.mac_background_feedback_enable) {
                        io.err << "background cua feedback enable backend is not configured\n";
                        exit_code = 2;
                        return;
                    }
                    exit_code = dependencies.mac_background_feedback_enable(*enable_options, io);
                });
            }
        }
        auto* motion = feedback->add_subcommand("motion", "Set the session cursor's motion: style, timing, effects and tuning");
        auto& motion_options = mac_background_feedback_motion_options;
        auto* motion_start = motion->add_option("--start-handle", motion_options.start_handle, "Arc control point near the start (fraction)");
        auto* motion_end = motion->add_option("--end-handle", motion_options.end_handle, "Arc control point near the end (fraction)");
        auto* motion_arc_size = motion->add_option("--arc-size", motion_options.arc_size, "Arc size (0 straight, 0.25 the style's own)");
        auto* motion_arc_flow = motion->add_option("--arc-flow", motion_options.arc_flow, "Arc asymmetry bias");
        auto* motion_spring = motion->add_option("--spring", motion_options.spring, "Arrival damping for the classic style");
        auto* motion_glide = motion->add_option("--glide-duration-ms", motion_options.glide_duration_ms, "Move duration in milliseconds (fixes the duration)");
        auto* motion_dwell = motion->add_option("--dwell-after-click-ms", motion_options.dwell_after_click_ms, "Pause after a click animation");
        auto* motion_idle = motion->add_option("--idle-hide-ms", motion_options.idle_hide_ms, "Hide the cursor after this idle time; 0 never hides");
        motion->add_option("--style", motion_options.style, "Driver 0.34+: signature_arc, spring_settle, magnetic, comet_swoop, adaptive or classic");
        motion->add_option("--timing", motion_options.timing, "Driver 0.34+: native, fitts, fixed, relaxed, steady, calm or deliberate");
        auto* motion_turn = motion->add_option("--turn-radius", motion_options.turn_radius, "Minimum turning radius of the classic glide path, in points");
        motion->add_option("--effect", mac_background_feedback_motion_effects, "NAME=on|off|default for trail, glow, magnet, ripple or squish; repeat or comma-separate");
        motion->callback([&, motion_start, motion_end, motion_arc_size, motion_arc_flow, motion_spring, motion_glide, motion_dwell, motion_idle, motion_turn]() {
            if (!dependencies.mac_background_feedback_motion) {
                io.err << "background cua feedback motion backend is not configured\n";
                exit_code = 2;
                return;
            }
            auto& options = mac_background_feedback_motion_options;
            options.has_start_handle = motion_start->count() > 0;
            options.has_end_handle = motion_end->count() > 0;
            options.has_arc_size = motion_arc_size->count() > 0;
            options.has_arc_flow = motion_arc_flow->count() > 0;
            options.has_spring = motion_spring->count() > 0;
            options.has_glide_duration_ms = motion_glide->count() > 0;
            options.has_dwell_after_click_ms = motion_dwell->count() > 0;
            options.has_idle_hide_ms = motion_idle->count() > 0;
            options.has_turn_radius = motion_turn->count() > 0;
            options.effects.clear();
            for (const auto& value : mac_background_feedback_motion_effects) {
                std::istringstream items{value};
                std::string item;
                while (std::getline(items, item, ',')) {
                    const auto separator = item.find('=');
                    if (item.empty()) continue;
                    if (separator == std::string::npos || separator == 0 || separator + 1 == item.size()) {
                        io.err << "background cua feedback motion --effect takes NAME=on|off|default, got: " << item << '\n';
                        exit_code = 2;
                        return;
                    }
                    options.effects.emplace_back(item.substr(0, separator), item.substr(separator + 1));
                }
            }
            if (!(options.has_start_handle || options.has_end_handle || options.has_arc_size || options.has_arc_flow || options.has_spring ||
                  options.has_glide_duration_ms || options.has_dwell_after_click_ms || options.has_idle_hide_ms || options.has_turn_radius ||
                  !options.style.empty() || !options.timing.empty() || !options.effects.empty())) {
                io.err << "background cua feedback motion requires at least one motion option\n";
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_feedback_motion(options, io);
        });
        auto* style = feedback->add_subcommand("style", "Legacy cursor colors/image (Cua Driver before 0.25; current Drivers use themes: background cua theme)");
        style->add_flag("--reset", mac_background_feedback_style_options.reset, "Reset agent-cursor style to Cua Driver defaults");
        auto* style_gradient = style->add_option("--gradient-colors", mac_background_feedback_style_gradient_colors, "Comma or plus separated CSS hex colors");
        auto* style_bloom = style->add_option("--bloom-color", mac_background_feedback_style_options.bloom_color, "CSS hex color for halo and focus rect");
        auto* style_image = style->add_option("--image-path", mac_background_feedback_style_options.image_path, "Path to PNG/JPEG/PDF/SVG cursor image, or empty path to clear");
        style->callback([&, style_gradient, style_bloom, style_image]() {
            if (!dependencies.mac_background_feedback_style) {
                io.err << "background cua feedback style backend is not configured\n";
                exit_code = 2;
                return;
            }
            auto& options = mac_background_feedback_style_options;
            options.has_gradient_colors = style_gradient->count() > 0;
            options.gradient_colors = split_delimited_values(mac_background_feedback_style_gradient_colors);
            options.has_bloom_color = style_bloom->count() > 0;
            options.has_image_path = style_image->count() > 0;
            if (!(options.reset || options.has_gradient_colors || options.has_bloom_color || options.has_image_path)) {
                io.err << "background cua feedback style requires --reset or at least one style option\n";
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_feedback_style(options, io);
        });
        auto* preset = feedback->add_subcommand("preset", "Apply a named visibility/motion preset (colors only on Drivers that still have custom styles)");
        preset->add_option("--name", mac_background_feedback_preset_options.name, "natural, fast, recording, or quiet");
        preset->callback([&]() {
            if (!dependencies.mac_background_feedback_preset) {
                io.err << "background cua feedback preset backend is not configured\n";
                exit_code = 2;
                return;
            }
            exit_code = dependencies.mac_background_feedback_preset(mac_background_feedback_preset_options, io);
        });
    };

    auto* background_cua = background->add_subcommand("cua", "Native Driver tools and transports; check catalog for installed support");
    background_cua->require_subcommand(1, 1);
    add_cua_operation_commands(background_cua);

    CuaControlOptions cua_setup_options{.operation = "setup"};
    CuaControlOptions cua_update_options{.operation = "update"};
    CuaControlOptions cua_tools_options{.operation = "tools"};
    CuaControlOptions cua_describe_options{.operation = "describe"};
    CuaControlOptions cua_catalog_options{.operation = "catalog"};
    CuaControlOptions cua_driver_options{.operation = "driver"};
    std::vector<std::unique_ptr<CuaControlOptions>> modern_cua_options;
    auto register_cua_controls = [&](CLI::App* parent) {
        auto bind = [&](CLI::App* command, CuaControlOptions& options) {
            command->callback([&, option_ptr = &options]() {
                if (!dependencies.cua_control) { io.err << "CUA control backend is not configured\n"; exit_code = 2; return; }
                exit_code = dependencies.cua_control(*option_ptr, io);
            });
        };
        auto* setup = parent->add_subcommand("setup", "Begin a CUA workflow: install if missing, apply an update (checked at most once a day), and start the native daemon");
        setup->add_flag("--no-update", cua_setup_options.no_update, "Skip automatic update for this workflow");
        setup->add_option("--startup-wait-ms", cua_setup_options.startup_wait_ms, "Wait for daemon readiness; does not limit tool execution")->check(CLI::NonNegativeNumber);
        bind(setup, cua_setup_options);
        auto* update = parent->add_subcommand("update", "Check the selected CUA release channel now (bypassing the Driver's cache); --apply installs the update");
        update->add_flag("--apply", cua_update_options.apply, "Apply the official update before a new workflow");
        bind(update, cua_update_options);
        bind(parent->add_subcommand("catalog", std::string{"Live Driver CLI and MCP schemas with Kiseki routes, reference "} + cua::reference_version), cua_catalog_options);
        auto* tools = parent->add_subcommand("tools", "List installed Driver tools");
        tools->add_flag("--json", cua_tools_options.json_schema, "Return live MCP schemas and annotations");
        bind(tools, cua_tools_options);
        auto* describe = parent->add_subcommand("describe", "Read the installed provider's exact JSON input schema");
        describe->add_option("tool", cua_describe_options.tool)->required();
        describe->add_flag("--json", cua_describe_options.json_schema, "Return the complete tool entry as JSON");
        bind(describe, cua_describe_options);
        auto* driver = parent->add_subcommand("driver", "Pass arguments to cua-driver, e.g. driver -- channel status --json");
        driver->add_option("arguments", cua_driver_options.driver_arguments)->required()->expected(-1);
        bind(driver, cua_driver_options);
        auto modern_tool = [&](CLI::App* group, const std::string& verb, const std::string& tool, bool named_session) {
            auto options = std::make_unique<CuaControlOptions>();
            options->operation = "call"; options->tool = tool; options->default_session = named_session;
            auto* command = group->add_subcommand(verb, tool.empty()
                ? (named_session ? "Call any tool using the Kiseki session" : "Call any tool with unchanged JSON")
                : "Native CUA " + tool + " (availability depends on the installed Driver)");
            if (tool.empty()) command->add_option("tool", options->tool)->required();
            command->add_option("--session", options->session, "Explicit session, mutually exclusive with JSON session");
            auto* json_option = command->add_option("--json", options->json_arguments, "Full provider JSON arguments");
            command->add_option("--file", options->arguments_file, "UTF-8 JSON file, or - for stdin")->excludes(json_option);
            command->add_option("--output", options->output_path, "Save first returned image");
            bind(command, *options);
            modern_cua_options.push_back(std::move(options));
        };
        modern_tool(parent, "call", "", false);
        modern_tool(parent, "tool", "", true);
        std::map<std::string, CLI::App*> groups;
        for (const auto& entry : cua::shortcuts) {
            CLI::App* group = parent;
            if (*entry.group) {
                auto& child = groups[entry.group];
                if (!child) {
                    child = parent->add_subcommand(entry.group, "Native CUA tools with complete JSON arguments");
                    child->require_subcommand(1, 1);
                }
                group = child;
            }
            modern_tool(group, entry.verb, entry.name, entry.named);
        }
        for (const auto& entry : cua::native_commands) {
            const auto* family = entry.name;
            auto options = std::make_unique<CuaControlOptions>();
            options->operation = "driver";
            auto* command = parent->add_subcommand(entry.verb, std::string("Forward cua-driver ") + family + " with live stdio; place flags after --");
            command->add_option("arguments", options->driver_arguments)->expected(-1);
            auto* selected = options.get();
            command->callback([&, selected, family]() {
                if (!dependencies.cua_control) { io.err << "CUA control backend is not configured\n"; exit_code = 2; return; }
                auto request = *selected;
                request.driver_arguments.insert(request.driver_arguments.begin(), family);
                exit_code = dependencies.cua_control(request, io);
            });
            modern_cua_options.push_back(std::move(options));
        }

    };
    register_cua_controls(background_cua);

    // The general Cua SDK CLI and companion products can operate on remote
    // resources. Keep these explicit commands outside local background input.
    auto* ecosystem = app.add_subcommand("cua", "Optional Cua CLI, Spaces, sandboxes, VMs, benchmarks and agents");
    ecosystem->require_subcommand(1, 1);
    auto companion = [&](const char* verb, std::string help, const char* provider,
                         std::vector<std::string> prefix, bool accept_args = true) {
        auto request = std::make_unique<CuaControlOptions>();
        request->operation = provider ? "companion" : "providers";
        if (provider) request->tool = provider;
        auto* selected = request.get();
        auto* command = ecosystem->add_subcommand(verb, std::move(help));
        if (accept_args) command->add_option("arguments", selected->driver_arguments)->expected(-1);
        command->callback([&, selected, prefix = std::move(prefix)]() {
            if (!dependencies.cua_control) { io.err << "CUA control backend is not configured\n"; exit_code = 2; return; }
            auto options = *selected;
            options.driver_arguments.insert(options.driver_arguments.begin(), prefix.begin(), prefix.end());
            exit_code = dependencies.cua_control(options, io);
        });
        modern_cua_options.push_back(std::move(request));
    };
    companion("providers", "List installed Cua programs as JSON without running them", nullptr, {}, false);
    companion("catalog", "Read the installed Cua SDK CLI and MCP catalog", "cli", {"dump-docs", "--type", "all"}, false);
    for (const auto& program : kiseki::platform::session::cua_companions)
        companion(program.route, std::string{program.description} + " (use -- before flags)", program.route, {});
    for (const auto* family : cua::cli_families)
        companion(family, std::string{"Forward cua "} + family + " (use -- before flags)", "cli", {family});


    auto* permissions = app.add_subcommand("permissions", "Platform permission helper commands");
    permissions->require_subcommand(1);
    auto* mac_permissions = permissions->add_subcommand("macos", "macOS Screen Recording and Accessibility permission helpers");
    mac_permissions->require_subcommand(1);

    auto* mac_screen_recording = mac_permissions->add_subcommand("screen-recording", "Check or request macOS Screen Recording permission for the current CLI host");
    mac_screen_recording->add_flag("--prompt", mac_screen_recording_options.prompt, "Ask macOS to show the Screen Recording permission prompt when possible");
    mac_screen_recording->add_flag("--open-settings", mac_screen_recording_options.open_settings, "Open the Screen Recording settings pane if permission is missing");
    mac_screen_recording->add_flag("--json", mac_screen_recording_options.json, "Print machine-readable status; exit code is 2 when not granted");
    mac_screen_recording->callback([&]() {
        if (!dependencies.macos_screen_recording_permission) {
            io.err << "macOS Screen Recording permission backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.macos_screen_recording_permission(mac_screen_recording_options, io);
    });

    auto* mac_accessibility = mac_permissions->add_subcommand("accessibility", "Check or request macOS Accessibility permission for the current CLI host");
    mac_accessibility->add_flag("--prompt", mac_accessibility_options.prompt, "Ask macOS to show the Accessibility permission prompt when possible");
    mac_accessibility->add_flag("--open-settings", mac_accessibility_options.open_settings, "Open the Accessibility settings pane if permission is missing");
    mac_accessibility->add_flag("--json", mac_accessibility_options.json, "Print machine-readable status; exit code is 2 when not granted");
    mac_accessibility->callback([&]() {
        if (!dependencies.macos_accessibility_permission) {
            io.err << "macOS Accessibility permission backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.macos_accessibility_permission(mac_accessibility_options, io);
    });

    auto* daemon = app.add_subcommand("daemon", "Background daemon commands");
    daemon->require_subcommand(1);
    auto* daemon_run = daemon->add_subcommand("run", "Run heartbeat notification daemon");
    daemon_run->add_flag("--once", daemon_options.once, "Run one heartbeat cycle and exit");
    daemon_run->callback([&]() {
        if (!dependencies.run_daemon) {
            io.err << "daemon backend is not configured\n";
            exit_code = 2;
            return;
        }
        const auto store = make_store();
        exit_code = dependencies.run_daemon(daemon_options, store.path(), io);
    });

    auto *input_sequence =
        input->add_subcommand("sequence", "Run a JSON sequence of keyboard, mouse, and timed steps in one process");
    input_sequence->add_option("--file", macro_options.path, "Sequence JSON file")->required();
    input_sequence->callback([&]() {
        if (!prepare_input_driver())
            return;
        exit_code = run_macro_command(macro_options, dependencies, io);
    });

    auto* macro = app.add_subcommand("macro", "Macro commands");
    macro->require_subcommand(1);
    auto* macro_validate = macro->add_subcommand("validate", "Validate a JSON macro file");
    macro_validate->add_option("--file", macro_options.path, "Macro JSON file")->required();
    macro_validate->callback([&]() {
        exit_code = validate_macro_command(macro_options, io);
    });

    auto* macro_run = macro->add_subcommand("run", "Run a JSON macro file");
    macro_run->add_option("--file", macro_options.path, "Macro JSON file")->required();
    macro_run->callback([&]() {
        if (!prepare_input_driver())
            return;
        exit_code = run_macro_command(macro_options, dependencies, io);
    });

    auto* teach = app.add_subcommand("teach", "Teaching recording commands");
    teach->require_subcommand(1);

    auto* teach_record = teach->add_subcommand("record", "Toggle an Agivar-style teaching recording; run again to stop");
    teach_record->add_option("-o,--output", teach_record_options.output_directory, "Output teaching bundle directory; defaults to artifacts/teach/<timestamp>");
    teach_record->add_option("--duration-ms", teach_record_options.duration_ms, "Optional maximum recording duration in milliseconds; 0 records until stopped");
    teach_record->add_option("--frame-interval-ms", teach_record_options.frame_interval_ms, "Keyframe interval in milliseconds");
    teach_record->add_option(
        "--event-poll-ms", teach_record_options.event_poll_ms,
        "Event queue drain interval; also the interval for the explicitly marked polling fallback");
    teach_record->add_option("--stop-timeout-ms", teach_record_options.stop_timeout_ms, "Milliseconds to wait for a stopped background recording to finalize");
    teach_record->add_option("--video-keyframe-interval-ms", teach_record_options.video_keyframe_interval_ms, "Minimum spacing for extracted video review keyframes");
    teach_record->add_option("--video-keyframe-max", teach_record_options.video_keyframe_max, "Maximum extracted video review keyframes");
    teach_record->add_flag("--no-video-keyframes", teach_record_options.no_video_keyframes, "Do not extract review keyframes from --video-file");
    teach_record->add_option("--title", teach_record_options.title, "Teaching title");
    teach_record->add_option("--text", teach_record_options.text, "Human teaching text");
    teach_record->add_option("--text-file", teach_record_options.text_file, "UTF-8 human teaching text file");
    teach_record->add_option("--video-file", teach_record_options.video_file, "Optional recorded video file for human review");
    teach_record->add_option("--audio-file", teach_record_options.audio_file, "Optional real audio file for human review or transcription");
    teach_record->add_option("--transcript-file", teach_record_options.transcript_file, "Optional existing transcript JSON/text file");
    teach_record->add_flag("--worker", teach_record_options.worker, "Internal teach recording worker process")->group("");
    teach_record->add_option("--state-file", teach_record_options.state_file, "Internal active recording state file")->group("");
    teach_record->add_option("--stop-file", teach_record_options.stop_file, "Internal recording stop request file")->group("");
    teach_record->callback([&]() {
        if (!dependencies.teach_record) {
            io.err << "teach record backend is not configured\n";
            exit_code = 2;
            return;
        }
        if (!teach_record_options.text_file.empty()) {
            try {
                teach_record_options.text = read_text_file(teach_record_options.text_file);
            } catch (const std::exception& error) {
                io.err << error.what() << '\n';
                exit_code = 2;
                return;
            }
        }
        exit_code = dependencies.teach_record(teach_record_options, io);
    });

    auto* teach_annotate = teach->add_subcommand("annotate", "Attach human guidance to a recorded keyframe or action");
    teach_annotate->add_option("--session", teach_annotate_options.session_directory, "Teaching bundle directory")->required();
    auto* teach_annotate_frame = teach_annotate->add_option("--frame-index", teach_annotate_options.frame_index, "Keyframe index");
    auto* teach_annotate_event = teach_annotate->add_option("--event-index", teach_annotate_options.event_index, "Event index");
    teach_annotate->add_option("--text", teach_annotate_options.text, "Annotation text");
    teach_annotate->add_option("--file", teach_annotate_options.text_file, "UTF-8 annotation text file");
    teach_annotate->callback([&]() {
        if (!dependencies.teach_annotate) {
            io.err << "teach annotate backend is not configured\n";
            exit_code = 2;
            return;
        }
        teach_annotate_options.has_frame_index = teach_annotate_frame->count() > 0;
        teach_annotate_options.has_event_index = teach_annotate_event->count() > 0;
        if (!teach_annotate_options.text_file.empty()) {
            try {
                teach_annotate_options.text = read_text_file(teach_annotate_options.text_file);
            } catch (const std::exception& error) {
                io.err << error.what() << '\n';
                exit_code = 2;
                return;
            }
        }
        exit_code = dependencies.teach_annotate(teach_annotate_options, io);
    });

    auto* teach_transcribe = teach->add_subcommand("transcribe", "Transcribe a real audio file with a local faster-whisper model, downloading it if missing");
    teach_transcribe->add_option("--audio-file", teach_transcribe_options.audio_file, "WAV or other faster-whisper-readable audio file")->required();
    teach_transcribe->add_option("-o,--output", teach_transcribe_options.output_path, "Transcript JSON output path")->required();
    teach_transcribe->add_option("--model", teach_transcribe_options.model_path, "Local faster-whisper model directory; downloaded here if missing");
    teach_transcribe->add_option("--model-id", teach_transcribe_options.model_id, "Hugging Face model id used when the local model is missing");
    teach_transcribe->add_option("--script", teach_transcribe_options.script_path, "Python helper script path");
    teach_transcribe->add_option("--language", teach_transcribe_options.language, "Optional language code");
    teach_transcribe->add_option("--device", teach_transcribe_options.device, "faster-whisper device, such as auto, cpu, or cuda");
    teach_transcribe->add_option("--compute-type", teach_transcribe_options.compute_type, "faster-whisper compute type, such as auto, int8, or float16");
    teach_transcribe->callback([&]() {
        if (!dependencies.teach_transcribe) {
            io.err << "teach transcribe backend is not configured\n";
            exit_code = 2;
            return;
        }
        exit_code = dependencies.teach_transcribe(teach_transcribe_options, io);
    });

    auto* modes = app.add_subcommand("modes", "Print operation and screenshot mode selection guide");
    modes->add_flag("--json", modes_json, "Print machine-readable mode guide");
    modes->callback([&]() {
        if (modes_json) {
            io.out << operation_modes_json_with_availability().dump(2) << '\n';
            return;
        }
        print_operation_modes(io);
    });

    app.add_subcommand("capabilities", "Print foundation capabilities")->callback([&]() {
        apply_driver_settings();
        auto json = to_json(kiseki::platform::runtime_capabilities());
        const auto status = kiseki::platform::input::driver_status();
        json["input"]["driverBackend"] = {
            {"requestedType", status.requested_type},
            {"selectedType", status.selected_type},
            {"argument", status.argument},
            {"source", status.source},
            {"loaded", status.loaded},
            {"initialized", status.initialized},
            {"verified", status.verified},
            {"verifyAttempted", status.verify_attempted},
            {"state", status.state},
            {"detail", status.detail},
        };
        io.out << json.dump(2) << '\n';
    });

    app.add_subcommand("doctor", "Print diagnostics")->callback([&]() {
        apply_driver_settings();
        io.out << "Kiseki Input doctor\n";
        io.out << "Version: " << kiseki::core::version() << '\n';
        io.out << "Config path: " << path_to_utf8(active_config_path()) << '\n';

        const auto result = make_store().load_or_default();
        if (result.ok) {
            io.out << "Config: valid\n";
        } else {
            io.out << "Config: invalid: " << result.error << '\n';
        }

        const auto capabilities = kiseki::platform::runtime_capabilities();
        const auto driver = kiseki::platform::input::driver_status();
        io.out << "Capabilities:\n";
        io.out << "  Input driver backend: " << availability(capabilities.input.driver);
        if (driver.loaded) {
            io.out << " (requested " << driver.requested_type << ", selected " << driver.selected_type << ", "
                   << driver.state;
            if (driver.source != "default")
                io.out << ", from " << driver.source;
            io.out << ")";
        }
        io.out << '\n';
        if (driver.loaded && !driver.detail.empty())
            io.out << "    Driver detail: " << driver.detail << '\n';
        io.out << "  System input backend: " << availability(capabilities.input.system) << '\n';
        io.out << "  Background-window input: " << availability(capabilities.input.background_window) << '\n';
        io.out << "  Desktop screenshot: " << availability(capabilities.capture.desktop) << '\n';
        io.out << "  Window screenshot: " << availability(capabilities.capture.window) << '\n';
        io.out << "  Screenshot burst: " << availability(capabilities.capture.burst) << '\n';
        io.out << "  Background desktop session: " << availability(capabilities.session.background_desktop) << '\n';
        io.out << "  CUA background operation: " << availability(capabilities.session.cua_background) << '\n';
        io.out << "  macOS CUA wrapper: " << availability(capabilities.session.macos_cua_background) << '\n';
        io.out << "Mode split:\n";
        io.out << "  Current-session input: kiseki input ...\n";
        io.out << "  Current-session screenshots: kiseki screenshot desktop|burst|window|window-burst ...\n";
        io.out << "  Background screenshots: kiseki background window screenshot; background desktop screenshot; background cua screenshot/state --output\n";
        io.out << "  Machine-readable guide: kiseki modes --json\n";

        io.out << "Limitations:\n";
        for (const auto& limitation : capabilities.limitations) {
            io.out << "  - " << limitation << '\n';
        }
    });

    if (is_version_json_request(args)) {
        io.out << version_json().dump(2) << '\n';
        return 0;
    }

    if (const auto removed_message = removed_background_command_message(args); !removed_message.empty()) {
        io.err << removed_message << '\n';
        return 2;
    }

    const auto normalized_args = normalize_integrated_commands(app, args);
    std::vector<std::string> parse_args;
    parse_args.reserve(normalized_args.size() + 1);
    parse_args.emplace_back("kiseki");
    parse_args.insert(parse_args.end(), normalized_args.begin(), normalized_args.end());

    std::vector<char*> argv;
    argv.reserve(parse_args.size());
    for (std::string& arg : parse_args) {
        argv.push_back(arg.data());
    }

    try {
        app.parse(static_cast<int>(argv.size()), argv.data());
    } catch (const CLI::ParseError& error) {
        return app.exit(error, io.out, io.err) == 0 ? 0 : 2;
    } catch (const std::exception& error) {
        io.err << error.what() << '\n';
        return 2;
    }

    const auto synchronized = kiseki::platform::input::synchronize_input();
    if (!synchronized.ok) {
        io.err << synchronized.error << '\n';
        if (exit_code == 0)
            exit_code = synchronized.code;
    }
    return exit_code;
}

}
