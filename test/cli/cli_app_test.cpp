#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "cli/app.hpp"
#include "platform/input/sequence_support.hpp"

#ifdef __linux__
#include <unistd.h>
#endif

TEST_CASE("CUA lifecycle and raw native commands preserve their CLI arguments") {
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    std::vector<kiseki::cli::CuaControlOptions> calls;
    dependencies.cua_control = [&](const kiseki::cli::CuaControlOptions& options, kiseki::cli::Io) {
        calls.push_back(options);
        return 0;
    };
    const auto run = [&](std::vector<std::string> arguments) {
        return kiseki::cli::run(arguments, "unused-cua-config.json", {out, err}, dependencies);
    };
    REQUIRE(run({"background", "cua", "setup", "--no-update", "--startup-wait-ms", "90000"}) == 0);
    REQUIRE(calls.back().no_update);
    REQUIRE(calls.back().startup_wait_ms == 90000);
    REQUIRE(run({"background", "cua", "update", "--apply"}) == 0);
    REQUIRE(calls.back().apply);
    REQUIRE(run({"background", "cua", "call", "future_tool", "--json", R"({"steps":100000,"future_field":"kept"})"}) == 0);
    REQUIRE(calls.back().tool == "future_tool");
    REQUIRE(nlohmann::json::parse(calls.back().json_arguments)["steps"] == 100000);
    REQUIRE(run({"background", "cua", "driver", "--", "channel", "status", "--json"}) == 0);
    REQUIRE(calls.back().driver_arguments == std::vector<std::string>{"channel", "status", "--json"});
    REQUIRE(run({"background", "cua", "driver", "--", "call", "--help"}) == 0);
    REQUIRE(calls.back().driver_arguments == std::vector<std::string>{"call", "--help"});
    REQUIRE_FALSE(calls.back().stdio);
    REQUIRE(run({"background", "cua", "driver", "--stdio", "--", "call", "future_tool"}) == 0);
    REQUIRE(calls.back().stdio);
    REQUIRE(calls.back().driver_arguments == std::vector<std::string>{"call", "future_tool"});
    REQUIRE(run({"background", "cua", "doctor", "--", "--json"}) == 0);
    REQUIRE_FALSE(calls.back().stdio);
    REQUIRE(run({"background", "cua", "catalog"}) == 0);
    REQUIRE(calls.back().operation == "catalog");
    REQUIRE(run({"background", "cua", "tools", "--json"}) == 0);
    REQUIRE(calls.back().json_schema);
    REQUIRE(run({"background", "cua", "describe", "future_tool", "--json"}) == 0);
    REQUIRE(calls.back().json_schema);
    REQUIRE(calls.back().tool == "future_tool");
    REQUIRE(run({"background", "cua", "call", "future_tool", "--file", "-"}) == 0);
    REQUIRE(calls.back().arguments_file == "-");
    const auto count = calls.size();
    REQUIRE(run({"background", "cua", "call", "click", "--json", "{}", "--file", "request.json"}) != 0);
    REQUIRE(calls.size() == count);
}

TEST_CASE("Background dispatch distinguishes global options, literal help values and help flags") {
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    int calls = 0;
    dependencies.mac_background_windows = [&](const kiseki::cli::MacBackgroundWindowsOptions& options, kiseki::cli::Io) {
        ++calls;
        REQUIRE(options.app == "--help");
        return 0;
    };
    dependencies.mac_background_status = [&](const auto&, kiseki::cli::Io) {
        ++calls;
        return 0;
    };
    const auto run = [&](std::vector<std::string> args) {
        return kiseki::cli::run(args, "unused-cua-config.json", {out, err}, dependencies);
    };
    REQUIRE(run({"background", "cua", "windows", "--app", "--help"}) == 0);
    REQUIRE(calls == 1);
    REQUIRE(run({"--driver-type", "any", "--driver-arg=1", "--driver-reverify", "background", "cua", "status"}) == 0);
    REQUIRE(calls == 2);
    REQUIRE(out.str().empty());
    REQUIRE(run({"background", "window", "screenshot", "--json", "--help"}) == 0);
    REQUIRE(out.str().find("kiseki background window screenshot") != std::string::npos);
    REQUIRE(run({"background", "cua", "state", "--help"}) == 0);
    REQUIRE(out.str().find("invalidated_snapshot_ids") != std::string::npos);
    REQUIRE(calls == 2);
}

TEST_CASE("CLI usage errors return 2 and help still succeeds") {
    std::ostringstream out, err;
    const auto run = [&](std::vector<std::string> args) {
        return kiseki::cli::run(args, "unused-config.json", {out, err}, {});
    };
    REQUIRE(run({"input", "key"}) == 2);
    REQUIRE(run({"input", "mouse", "--click-count", "-1"}) == 2);
    REQUIRE(run({"background", "cua", "state", "--unknown"}) == 2);
    REQUIRE_FALSE(err.str().empty());
    REQUIRE(run({"input", "key", "--help"}) == 0);
    REQUIRE_FALSE(out.str().empty());
}

TEST_CASE("CUA CLI accepts a native launch path and full snapshot target identity") {
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    int calls = 0;
    dependencies.mac_background_launch = [&](const kiseki::cli::MacBackgroundLaunchOptions& options, kiseki::cli::Io) {
        REQUIRE(options.launch_path == "native application path");
        REQUIRE(options.arguments == std::vector<std::string>{"literal argument"});
        ++calls;
        return 0;
    };
    dependencies.mac_background_click = [&](const kiseki::cli::MacBackgroundClickOptions& options, kiseki::cli::Io) {
        REQUIRE(options.window_id == 1099511627793ULL);
        REQUIRE(options.element_index == 7);
        REQUIRE(options.snapshot_id == "snapshot-7");
        REQUIRE(options.element_token == "opaque-token");
        ++calls;
        return 0;
    };
    REQUIRE(kiseki::cli::run({"background", "cua", "launch", "--launch-path", "native application path", "--arg", "literal argument"},
        "unused-cua-config.json", {out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "click", "--pid", "42", "--window-id", "1099511627793", "--element-index", "7",
        "--snapshot-id", "snapshot-7", "--element-token", "opaque-token"}, "unused-cua-config.json", {out, err}, dependencies) == 0);
    REQUIRE(calls == 2);
}

namespace {

class TempConfigDirectory {
public:
    TempConfigDirectory()
        : path_{std::filesystem::temp_directory_path() / unique_name()} {
        std::filesystem::create_directories(path_);
    }

    ~TempConfigDirectory() {
        std::error_code error_code;
        std::filesystem::remove_all(path_, error_code);
    }

    std::filesystem::path file(std::string_view filename) const {
        return path_ / filename;
    }

private:
    static std::string unique_name() {
        static std::atomic<std::uint64_t> counter{0};
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        return "kiseki-cli-app-test-" + std::to_string(ticks) + "-" +
               std::to_string(counter.fetch_add(1));
    }

    std::filesystem::path path_;
};

struct CliResult {
    int code;
    std::string out;
    std::string err;
};

CliResult run_cli(const std::vector<std::string>& args, const std::filesystem::path& config_path) {
    std::ostringstream out;
    std::ostringstream err;

    const int code = kiseki::cli::run(args, config_path, kiseki::cli::Io{out, err});

    return CliResult{
        .code = code,
        .out = out.str(),
        .err = err.str(),
    };
}

void write_text(const std::filesystem::path& path, std::string_view content) {
    std::ofstream file{path};
    file << content;
}

}

TEST_CASE("config path prints injected config path") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"config", "path"}, path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out == path.string() + "\n");
    REQUIRE(result.err.empty());
}

TEST_CASE("global config option overrides active config path") {
    const TempConfigDirectory temp;
    const auto injected_path = temp.file("injected.json");
    const auto option_path = temp.file("option.json");

    const auto result = run_cli({"--config", option_path.string(), "config", "path"}, injected_path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out == option_path.string() + "\n");
    REQUIRE(result.err.empty());
}

TEST_CASE("config show prints default json when file is absent") {
    const TempConfigDirectory temp;
    const auto path = temp.file("missing.json");

    const auto result = run_cli({"config", "show"}, path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out.find("\"schemaVersion\": 1") != std::string::npos);
    REQUIRE(result.out.find("\"webui\"") != std::string::npos);
    REQUIRE(result.err.empty());
}

TEST_CASE("config show reports malformed config errors") {
    const TempConfigDirectory temp;
    const auto path = temp.file("malformed.json");
    write_text(path, "{\"webui\":");

    const auto result = run_cli({"config", "show"}, path);

    REQUIRE(result.code == 2);
    REQUIRE(result.out.empty());
    REQUIRE_FALSE(result.err.empty());
    REQUIRE(result.err.find("failed to parse config file") != std::string::npos);
}

TEST_CASE("config validate reports valid config") {
    const TempConfigDirectory temp;
    const auto path = temp.file("missing.json");

    const auto result = run_cli({"config", "validate"}, path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out == "configuration is valid\n");
    REQUIRE(result.err.empty());
}

TEST_CASE("config validate reports invalid config errors") {
    const TempConfigDirectory temp;
    const auto path = temp.file("invalid.json");
    write_text(path, "{\"webui\":{\"port\":0}}");

    const auto result = run_cli({"config", "validate"}, path);

    REQUIRE(result.code == 2);
    REQUIRE(result.out.empty());
    REQUIRE(result.err.find("webui.port") != std::string::npos);
}

TEST_CASE("capabilities prints foundation capability json") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"capabilities"}, path);
    const auto json = nlohmann::json::parse(result.out);

    REQUIRE(result.code == 0);
    REQUIRE(json.at("input").at("backgroundWindow").is_boolean());
    REQUIRE(json.at("capture").at("window").is_boolean());
    REQUIRE(json.at("session").at("backgroundDesktop").is_boolean());
    REQUIRE(json.at("session").at("cuaBackground").is_boolean());
    REQUIRE(json.at("session").at("macosCuaBackground").is_boolean());
    REQUIRE(json.at("observation").at("windowTree").is_boolean());
    REQUIRE(json.at("observation").at("windowsUia").is_boolean());
    REQUIRE(json.at("observation").at("macosAx").is_boolean());
    REQUIRE(json.at("limitations").is_array());
    REQUIRE_FALSE(json.at("limitations").empty());
    REQUIRE(result.err.empty());
}

TEST_CASE("capabilities reports the driver backend type and verification state") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"capabilities"}, path);
    const auto json = nlohmann::json::parse(result.out);
    const auto &backend = json.at("input").at("driverBackend");

    REQUIRE(result.code == 0);
    REQUIRE(backend.at("requestedType").is_string());
    REQUIRE(backend.at("selectedType").is_string());
    REQUIRE(backend.at("state").is_string());
    REQUIRE(backend.at("loaded").is_boolean());
    REQUIRE(backend.at("verified").is_boolean());
    // Diagnostics never claim verification without proof; printing capabilities must not run
    // the cursor-moving self-test, so verification stays unattempted here.
    REQUIRE(backend.at("verifyAttempted").get<bool>() == false);
    REQUIRE(backend.at("verified").get<bool>() == false);
}

TEST_CASE("invalid driver type is rejected before any input is sent") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result =
        run_cli({"--driver-type", "turbo", "input", "mouse", "--backend", "driver", "--dx", "0", "--dy", "0"}, path);

    REQUIRE(result.code == 2);
    REQUIRE(result.err.find("turbo") != std::string::npos);
}

TEST_CASE("doctor prints diagnostic text with foundation limitations") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"doctor"}, path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out.find("Kiseki Input doctor") != std::string::npos);
    REQUIRE(result.out.find("Config path:") != std::string::npos);
    REQUIRE(result.out.find("Input driver backend:") != std::string::npos);
    REQUIRE(result.out.find("System input backend:") != std::string::npos);
    REQUIRE(result.out.find("Background-window input:") != std::string::npos);
    REQUIRE(result.out.find("Desktop screenshot:") != std::string::npos);
    REQUIRE(result.out.find("Window screenshot:") != std::string::npos);
    REQUIRE(result.out.find("Screenshot burst:") != std::string::npos);
    REQUIRE(result.out.find("Background desktop session:") != std::string::npos);
    REQUIRE(result.out.find("CUA background operation:") != std::string::npos);
    REQUIRE(result.out.find("macOS CUA wrapper:") != std::string::npos);
    REQUIRE(result.out.find("Mode split:") != std::string::npos);
    REQUIRE(result.out.find("Machine-readable guide: kiseki modes --json") != std::string::npos);
    REQUIRE(result.out.find("Limitations:") != std::string::npos);
    REQUIRE(result.out.find("WebUI API is configuration-only") != std::string::npos);
    REQUIRE(result.err.empty());
}

TEST_CASE("modes command explains background and non-background command families") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"modes"}, path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out.find("Non-background operations: kiseki input") != std::string::npos);
    REQUIRE(result.out.find("Non-background screenshots: kiseki screenshot desktop|burst|window|window-burst") != std::string::npos);
    REQUIRE(result.out.find("Background screenshots: kiseki background window screenshot") != std::string::npos);
    REQUIRE(result.out.find("Do not verify background actions with kiseki screenshot desktop") != std::string::npos);
    REQUIRE(result.err.empty());
}

TEST_CASE("modes json separates screenshot and operation families") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"modes", "--json"}, path);
    const auto json = nlohmann::json::parse(result.out);

    REQUIRE(result.code == 0);
    REQUIRE(json.at("schemaVersion") == 1);
    REQUIRE(json.at("operationFamilies").at("nonBackground").at(0) == "kiseki input key|combo|text|mouse|drag");
    REQUIRE(json.at("screenshotFamilies").at("nonBackground").at(0) == "kiseki screenshot desktop");
    REQUIRE(json.at("screenshotFamilies").at("background").at(0) == "kiseki background window screenshot");
    REQUIRE(json.at("modeMatrix").at(0).at("background") == false);
    REQUIRE(json.at("modeMatrix").at(1).at("background") == true);
    REQUIRE(result.err.empty());
}

TEST_CASE("macos screen recording permission command routes prompt and settings options") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.macos_screen_recording_permission = [&](const kiseki::cli::MacPermissionOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.prompt);
        REQUIRE(options.open_settings);
        called = true;
        io.out << "screen recording permission ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"permissions", "macos", "screen-recording", "--prompt", "--open-settings"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "screen recording permission ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("macos accessibility permission command routes prompt and settings options") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.macos_accessibility_permission = [&](const kiseki::cli::MacPermissionOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.prompt);
        REQUIRE(options.open_settings);
        called = true;
        io.out << "accessibility permission ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"permissions", "macos", "accessibility", "--prompt", "--open-settings"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "accessibility permission ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("doctor reports invalid config details") {
    const TempConfigDirectory temp;
    const auto path = temp.file("invalid.json");
    write_text(path, "{\"webui\":{\"port\":0}}");

    const auto result = run_cli({"doctor"}, path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out.find("Config: invalid") != std::string::npos);
    REQUIRE(result.out.find("webui.port") != std::string::npos);
    REQUIRE(result.err.empty());
}

TEST_CASE("run rejects argv style args containing executable name") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"kiseki", "doctor"}, path);

    REQUIRE(result.code != 0);
    REQUIRE(result.out.empty());
    REQUIRE_FALSE(result.err.empty());
}

TEST_CASE("unknown command reports parse error") {
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    const auto result = run_cli({"unknown"}, path);

    REQUIRE(result.code != 0);
    REQUIRE(result.out.empty());
    REQUIRE_FALSE(result.err.empty());
}

TEST_CASE("config-ui launches configured local web server") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    kiseki::cli::Dependencies dependencies;
    dependencies.launch_config_ui = [&](const kiseki::cli::WebUiLaunchOptions& options,
                                        const std::filesystem::path& config_path,
                                        kiseki::cli::Io io) {
        REQUIRE(options.host == "127.0.0.1");
        REQUIRE(options.port == 8787);
        REQUIRE(config_path == path);
        io.out << "fake launch\n";
        return 0;
    };

    const int code = kiseki::cli::run({"config-ui"}, path, kiseki::cli::Io{out, err}, dependencies);

    REQUIRE(code == 0);
    REQUIRE(out.str() == "fake launch\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("config-ui rejects non-loopback host unless allow-non-loopback is passed") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");
    bool launched = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.launch_config_ui = [&](const kiseki::cli::WebUiLaunchOptions&,
                                        const std::filesystem::path&,
                                        kiseki::cli::Io) {
        launched = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"config-ui", "--host", "0.0.0.0", "--port", "9001"},
        path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 2);
    REQUIRE_FALSE(launched);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().find("--allow-non-loopback") != std::string::npos);
}

TEST_CASE("config-ui command line options override configured host and port when explicitly allowed") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");

    kiseki::cli::Dependencies dependencies;
    dependencies.launch_config_ui = [&](const kiseki::cli::WebUiLaunchOptions& options,
                                        const std::filesystem::path&,
                                        kiseki::cli::Io) {
        REQUIRE(options.host == "0.0.0.0");
        REQUIRE(options.port == 9001);
        REQUIRE(options.allow_non_loopback);
        return 0;
    };

    const int code = kiseki::cli::run(
        {"config-ui", "--host", "0.0.0.0", "--port", "9001", "--allow-non-loopback"},
        path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("input text accepts literal -h value without tripping help flag") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto path = temp.file("config.json");
    std::string typed;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_text = [&](const kiseki::cli::InputTextOptions& options, kiseki::cli::Io) {
        typed = options.text;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"input", "text", "--text", "-h"},
        path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(typed == "-h");
    REQUIRE(err.str().empty());
}

TEST_CASE("config-ui reports invalid config without launching") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto path = temp.file("invalid.json");
    write_text(path, "{\"webui\":{\"port\":0}}");
    bool launched = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.launch_config_ui = [&](const kiseki::cli::WebUiLaunchOptions&,
                                        const std::filesystem::path&,
                                        kiseki::cli::Io) {
        launched = true;
        return 0;
    };

    const int code = kiseki::cli::run({"config-ui"}, path, kiseki::cli::Io{out, err}, dependencies);

    REQUIRE(code == 2);
    REQUIRE_FALSE(launched);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().find("config error:") != std::string::npos);
    REQUIRE(err.str().find("webui.port") != std::string::npos);
}

TEST_CASE("screenshot desktop command captures to requested output") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto output_path = temp.file("desktop.bmp");

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_desktop = [&](const kiseki::cli::ScreenshotDesktopOptions& options,
                                       kiseki::cli::Io io) {
        REQUIRE(options.output_path == output_path);
        io.out << "captured " << options.output_path.string() << '\n';
        return 0;
    };

    const int code = kiseki::cli::run(
        {"screenshot", "desktop", "--output", output_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(out.str().find("captured") != std::string::npos);
    REQUIRE(err.str().empty());
}

TEST_CASE("screenshot burst command passes frame count and fps") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto output_dir = temp.file("frames");

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_burst = [&](const kiseki::cli::ScreenshotBurstOptions& options,
                                     kiseki::cli::Io io) {
        REQUIRE(options.output_directory == output_dir);
        REQUIRE(options.prefix == "shot");
        REQUIRE(options.frames == 8);
        REQUIRE(options.fps == 60);
        io.out << "burst ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"screenshot", "burst", "--directory", output_dir.string(), "--prefix", "shot", "--frames", "8", "--fps", "60"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(out.str() == "burst ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("screenshot window command is available with target selectors") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto output_path = temp.file("notepad.bmp");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_window = [&](const kiseki::cli::ScreenshotWindowOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.target.pid == 0);
        REQUIRE(options.target.window_id.empty());
        REQUIRE(options.output_path == output_path);
        called = true;
        io.out << "window ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"screenshot", "window", "--target-title", "Untitled", "--output", output_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "window ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("background window screenshot command uses the dedicated background capture backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto output_path = temp.file("paint-background.bmp");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_background_window = [&](const kiseki::cli::ScreenshotBackgroundWindowOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.target.title == "Paint");
        REQUIRE(options.target.pid == 1234);
        REQUIRE(options.target.window_id == "0x123");
        REQUIRE(options.output_path == output_path);
        called = true;
        io.out << "background window ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"background", "window", "screenshot", "--target-title", "Paint", "--target-pid", "1234", "--target-window-id", "0x123", "--output", output_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "background window ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("screenshot window burst command is available with target selectors") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto output_dir = temp.file("frames");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_window_burst = [&](const kiseki::cli::ScreenshotWindowBurstOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.output_directory == output_dir);
        REQUIRE(options.prefix == "frame");
        REQUIRE(options.frames == 8);
        REQUIRE(options.fps == 60);
        called = true;
        io.out << "window burst ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"screenshot", "window-burst", "--target-title", "Untitled", "--directory", output_dir.string(), "--frames", "8", "--fps", "60"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "window burst ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("target list command is available") {
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");

    const auto result = run_cli({"target", "list", "--help"}, config_path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out.find("List target windows") != std::string::npos);
    REQUIRE(result.out.find("--target-title") != std::string::npos);
    REQUIRE(result.err.empty());
}

TEST_CASE("target list command passes filters to backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.list_targets = [&](const kiseki::cli::TargetListOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.filter.title == "Notepad");
        REQUIRE(options.filter.pid == 1234);
        REQUIRE(options.filter.window_id == "0x123");
        called = true;
        io.out << "target list ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"target", "list", "--target-title", "Notepad", "--target-pid", "1234", "--target-window-id", "0x123"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "target list ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("target inspect command passes selected window to backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.inspect_target = [&](const kiseki::cli::TargetInspectOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.target.title == "Notepad");
        REQUIRE(options.target.pid == 4321);
        REQUIRE(options.target.window_id == "0x456");
        called = true;
        io.out << "target inspect ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"target", "inspect", "--target-title", "Notepad", "--target-pid", "4321", "--target-window-id", "0x456"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "target inspect ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("observe ui command passes selected target to non-visual backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.observe_ui = [&](const kiseki::cli::ObserveUiOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.target.title == "Krita");
        REQUIRE(options.target.pid == 17532);
        REQUIRE(options.target.window_id == "610");
        REQUIRE(options.provider == "uia");
        REQUIRE(options.max_depth == 6);
        REQUIRE(options.max_elements == 512);
        called = true;
        io.out << "observe ui ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {
            "observe", "ui",
            "--target-title", "Krita",
            "--target-pid", "17532",
            "--target-window-id", "610",
            "--provider", "uia",
            "--max-depth", "6",
            "--max-elements", "512",
        },
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "observe ui ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("input commands call injected backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    int calls = 0;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_key = [&](const kiseki::cli::InputKeyOptions& options, kiseki::cli::Io) {
        REQUIRE(options.key == "shift");
        REQUIRE(options.backend == "auto");
        ++calls;
        return 0;
    };
    dependencies.input_combo = [&](const kiseki::cli::InputComboOptions& options, kiseki::cli::Io) {
        REQUIRE(options.keys == "ctrl+shift+esc");
        REQUIRE(options.backend == "auto");
        ++calls;
        return 0;
    };
    dependencies.input_text = [&](const kiseki::cli::InputTextOptions& options, kiseki::cli::Io) {
        REQUIRE(options.text == "abc");
        ++calls;
        return 0;
    };
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions& options, kiseki::cli::Io) {
        REQUIRE(options.dx == 0);
        REQUIRE(options.dy == 0);
        REQUIRE(options.x == 0);
        REQUIRE(options.y == 0);
        REQUIRE(options.absolute == false);
        REQUIRE(options.backend == "auto");
        REQUIRE(options.click == "none");
        ++calls;
        return 0;
    };

    REQUIRE(kiseki::cli::run({"input", "key", "--key", "shift"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"input", "combo", "--keys", "ctrl+shift+esc"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"input", "text", "--text", "abc"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"input", "mouse", "--dx", "0", "--dy", "0"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(calls == 4);
    REQUIRE(err.str().empty());
}

TEST_CASE("background window input commands are available with target selectors") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    std::vector<std::string> calls;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_background_text = [&](const kiseki::cli::BackgroundTextOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.text == "abc");
        calls.push_back("text");
        return 0;
    };
    dependencies.input_background_key = [&](const kiseki::cli::BackgroundKeyOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.key == "enter");
        calls.push_back("key");
        return 0;
    };
    dependencies.input_background_mouse = [&](const kiseki::cli::BackgroundMouseOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.x == 10);
        REQUIRE(options.y == 20);
        REQUIRE(options.click == "left");
        calls.push_back("mouse");
        return 0;
    };
    dependencies.input_background_drag = [&](const kiseki::cli::BackgroundDragOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.path.filename() == "points.txt");
        calls.push_back("drag");
        return 0;
    };

    REQUIRE(kiseki::cli::run(
        {"background", "window", "text", "--target-title", "Untitled", "--text", "abc"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies) == 0);

    REQUIRE(kiseki::cli::run(
        {"background", "window", "key", "--target-title", "Untitled", "--key", "enter"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies) == 0);

    REQUIRE(kiseki::cli::run(
        {"background", "window", "mouse", "--target-title", "Untitled", "--x", "10", "--y", "20", "--click", "left"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies) == 0);

    REQUIRE(kiseki::cli::run(
        {"background", "window", "drag", "--target-title", "Untitled", "--file", "points.txt"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies) == 0);

    REQUIRE(calls == std::vector<std::string>{"text", "key", "mouse", "drag"});
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("input mouse command supports absolute coordinates and button transitions") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions& options, kiseki::cli::Io) {
        REQUIRE(options.dx == 0);
        REQUIRE(options.dy == 0);
        REQUIRE(options.x == 640);
        REQUIRE(options.y == 360);
        REQUIRE(options.absolute == true);
        REQUIRE(options.backend == "auto");
        REQUIRE(options.click == "left-down");
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"input", "mouse", "--x", "640", "--y", "360", "--click", "left-down"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("input combo command accepts explicit backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_combo = [&](const kiseki::cli::InputComboOptions& options, kiseki::cli::Io) {
        REQUIRE(options.keys == "win+r");
        REQUIRE(options.backend == "system");
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"input", "combo", "--keys", "win+r", "--backend", "system"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("input drag command passes path and backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto points_path = temp.file("points.txt");
    write_text(points_path, "10 20\n30 40\n");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_drag = [&](const kiseki::cli::InputDragOptions& options, kiseki::cli::Io) {
        REQUIRE(options.path == points_path);
        REQUIRE(options.backend == "system");
        REQUIRE(options.step_delay_ms == 7);
        REQUIRE(options.start_hold_ms == 20);
        REQUIRE(options.end_hold_ms == 30);
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {
            "input", "drag",
            "--file", points_path.string(),
            "--backend", "system",
            "--step-delay-ms", "7",
            "--start-hold-ms", "20",
            "--end-hold-ms", "30",
        },
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("background desktop integrated commands call injected backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto state_dir = temp.file("sessions");
    const auto screenshot_path = temp.file("desktop.bmp");
    std::vector<std::string> calls;

    kiseki::cli::Dependencies dependencies;
    dependencies.background_desktop_start = [&](const kiseki::cli::BackgroundDesktopStartOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.width == 1280);
        REQUIRE(options.height == 720);
        REQUIRE(options.depth == 24);
        REQUIRE(options.state_directory == state_dir);
        calls.push_back("start");
        return 0;
    };
    dependencies.background_desktop_stop = [&](const kiseki::cli::BackgroundDesktopStopOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.state_directory == state_dir);
        calls.push_back("stop");
        return 0;
    };
    dependencies.background_desktop_launch = [&](const kiseki::cli::BackgroundDesktopLaunchOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.state_directory == state_dir);
        REQUIRE(options.command == "xterm");
        calls.push_back("launch");
        return 0;
    };
    dependencies.background_desktop_screenshot = [&](const kiseki::cli::BackgroundDesktopScreenshotOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.state_directory == state_dir);
        REQUIRE(options.output_path == screenshot_path);
        calls.push_back("screenshot");
        return 0;
    };
    dependencies.background_desktop_text = [&](const kiseki::cli::BackgroundDesktopTextOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.state_directory == state_dir);
        REQUIRE(options.text == "abc");
        calls.push_back("text");
        return 0;
    };
    dependencies.background_desktop_key = [&](const kiseki::cli::BackgroundDesktopKeyOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.state_directory == state_dir);
        REQUIRE(options.key == "enter");
        calls.push_back("key");
        return 0;
    };
    dependencies.background_desktop_mouse = [&](const kiseki::cli::BackgroundDesktopMouseOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.state_directory == state_dir);
        REQUIRE(options.x == 10);
        REQUIRE(options.y == 20);
        REQUIRE(options.click == "left");
        calls.push_back("mouse");
        return 0;
    };

    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "start", "--display", ":99", "--width", "1280", "--height", "720", "--depth", "24", "--state-dir", state_dir.string()},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "launch", "--display", ":99", "--state-dir", state_dir.string(), "--command", "xterm"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "screenshot", "--display", ":99", "--state-dir", state_dir.string(), "--output", screenshot_path.string()},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "text", "--display", ":99", "--state-dir", state_dir.string(), "--text", "abc"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "key", "--display", ":99", "--state-dir", state_dir.string(), "--key", "enter"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "mouse", "--display", ":99", "--state-dir", state_dir.string(), "--x", "10", "--y", "20", "--click", "left"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "stop", "--display", ":99", "--state-dir", state_dir.string()},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);

    REQUIRE(calls == std::vector<std::string>{"start", "launch", "screenshot", "text", "key", "mouse", "stop"});
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("integrated background commands route to existing backend slices") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto screenshot_path = temp.file("window.bmp");
    const auto desktop_path = temp.file("desktop.bmp");
    std::vector<std::string> calls;

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_background_window = [&](const kiseki::cli::ScreenshotBackgroundWindowOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Paint");
        REQUIRE(options.output_path == screenshot_path);
        calls.push_back("window-screenshot");
        return 0;
    };
    dependencies.input_background_text = [&](const kiseki::cli::BackgroundTextOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.text == "abc");
        calls.push_back("window-text");
        return 0;
    };
    dependencies.input_background_key = [&](const kiseki::cli::BackgroundKeyOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.key == "enter");
        calls.push_back("window-key");
        return 0;
    };
    dependencies.input_background_mouse = [&](const kiseki::cli::BackgroundMouseOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Untitled");
        REQUIRE(options.x == 10);
        REQUIRE(options.y == 20);
        REQUIRE(options.click == "left");
        calls.push_back("window-mouse");
        return 0;
    };
    dependencies.input_background_drag = [&](const kiseki::cli::BackgroundDragOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Paint");
        REQUIRE(options.path.filename() == "points.txt");
        calls.push_back("window-drag");
        return 0;
    };
    dependencies.background_desktop_screenshot = [&](const kiseki::cli::BackgroundDesktopScreenshotOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":99");
        REQUIRE(options.output_path == desktop_path);
        calls.push_back("desktop-screenshot");
        return 0;
    };
    dependencies.mac_background_windows = [&](const kiseki::cli::MacBackgroundWindowsOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.has_pid);
        calls.push_back("cua-windows");
        return 0;
    };

    REQUIRE(kiseki::cli::run(
                {"background", "window", "screenshot", "--target-title", "Paint", "--output", screenshot_path.string()},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "window", "text", "--target-title", "Untitled", "--text", "abc"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "window", "key", "--target-title", "Untitled", "--key", "enter"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "window", "mouse", "--target-title", "Untitled", "--x", "10", "--y", "20", "--click", "left"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "window", "drag", "--target-title", "Paint", "--file", "points.txt"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"background", "desktop", "screenshot", "--display", ":99", "--output", desktop_path.string()},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(kiseki::cli::run(
                {"--config", config_path.string(), "background", "cua", "windows", "--pid", "123"},
                {},
                kiseki::cli::Io{out, err},
                dependencies) == 0);

    REQUIRE(calls == std::vector<std::string>{
        "window-screenshot",
        "window-text",
        "window-key",
        "window-mouse",
        "window-drag",
        "desktop-screenshot",
        "cua-windows"});
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("removed direct background commands fail before reaching backends") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_background_window = [&](const kiseki::cli::ScreenshotBackgroundWindowOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };
    dependencies.input_background_text = [&](const kiseki::cli::BackgroundTextOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };
    dependencies.input_background_key = [&](const kiseki::cli::BackgroundKeyOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };
    dependencies.input_background_mouse = [&](const kiseki::cli::BackgroundMouseOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };
    dependencies.input_background_drag = [&](const kiseki::cli::BackgroundDragOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };
    dependencies.background_desktop_screenshot = [&](const kiseki::cli::BackgroundDesktopScreenshotOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };
    dependencies.mac_background_windows = [&](const kiseki::cli::MacBackgroundWindowsOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };

    const std::vector<std::vector<std::string>> removed_commands{
        {"screenshot", "background-window", "--target-title", "Paint", "--output", "window.bmp"},
        {"input", "background-text", "--target-title", "Untitled", "--text", "abc"},
        {"input", "background-key", "--target-title", "Untitled", "--key", "enter"},
        {"input", "background-mouse", "--target-title", "Untitled", "--x", "10", "--y", "20"},
        {"input", "background-drag", "--target-title", "Paint", "--file", "points.txt"},
        {"background-desktop", "screenshot", "--display", ":99", "--output", "desktop.bmp"},
        {"cua-background", "windows"},
        {"mac-background", "windows"},
        {"background", "driver", "windows"},
    };

    for (const auto& command : removed_commands) {
        REQUIRE(kiseki::cli::run(command, config_path, kiseki::cli::Io{out, err}, dependencies) == 2);
    }

    REQUIRE_FALSE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().find("was removed") != std::string::npos);
}

TEST_CASE("background cua commands call injected CUA backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto screenshot_path = temp.file("safari.png");
    const auto text_path = temp.file("input.txt");
    const auto points_path = temp.file("points.txt");
    write_text(text_path, "hello");
    write_text(points_path, "1 2\n3 4\n5 6\n");
    std::vector<std::string> calls;

    kiseki::cli::Dependencies dependencies;
    dependencies.mac_background_status = [&](const kiseki::cli::MacBackgroundStatusOptions& options, kiseki::cli::Io) {
        REQUIRE(options.prompt);
        calls.push_back("status");
        return 0;
    };
    dependencies.mac_background_launch = [&](const kiseki::cli::MacBackgroundLaunchOptions& options, kiseki::cli::Io) {
        REQUIRE(options.bundle_id == "com.apple.Safari");
        REQUIRE(options.urls == std::vector<std::string>{"about:blank"});
        REQUIRE(options.new_instance);
        REQUIRE(options.arguments == std::vector<std::string>{"--test"});
        calls.push_back("launch");
        return 0;
    };
    dependencies.mac_background_windows = [&](const kiseki::cli::MacBackgroundWindowsOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.has_pid);
        REQUIRE(options.on_screen_only);
        calls.push_back("windows");
        return 0;
    };
    dependencies.mac_background_state = [&](const kiseki::cli::MacBackgroundStateOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.window_id == 456);
        REQUIRE(options.output_path == screenshot_path);
        REQUIRE(options.query == "button");
        calls.push_back("state");
        return 0;
    };
    dependencies.mac_background_screenshot = [&](const kiseki::cli::MacBackgroundScreenshotOptions& options, kiseki::cli::Io) {
        REQUIRE(options.window_id == 456);
        REQUIRE(options.output_path == screenshot_path);
        REQUIRE(options.format == "jpeg");
        REQUIRE(options.quality == 80);
        calls.push_back("screenshot");
        return 0;
    };
    dependencies.mac_background_click = [&](const kiseki::cli::MacBackgroundClickOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.window_id == 456);
        REQUIRE(options.has_window_id);
        REQUIRE(options.x == 10.0);
        REQUIRE(options.y == 20.0);
        REQUIRE(options.has_xy);
        REQUIRE_FALSE(options.has_element_index);
        REQUIRE(options.button == "double");
        REQUIRE(options.modifiers == std::vector<std::string>{"cmd", "shift"});
        calls.push_back("click");
        return 0;
    };
    dependencies.mac_background_text = [&](const kiseki::cli::MacBackgroundTextOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.text == "hello");
        REQUIRE(options.window_id == 456);
        REQUIRE(options.has_window_id);
        REQUIRE(options.element_index == 7);
        REQUIRE(options.has_element_index);
        REQUIRE(options.snapshot_id == "s00000007");
        REQUIRE(options.delay_ms == 15);
        calls.push_back("text");
        return 0;
    };
    dependencies.mac_background_key = [&](const kiseki::cli::MacBackgroundKeyOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.key == "return");
        REQUIRE(options.window_id == 456);
        REQUIRE(options.has_window_id);
        REQUIRE(options.modifiers == std::vector<std::string>{"cmd"});
        calls.push_back("key");
        return 0;
    };
    dependencies.mac_background_hotkey = [&](const kiseki::cli::MacBackgroundHotkeyOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.window_id == 456);
        REQUIRE(options.has_window_id);
        REQUIRE(options.keys == std::vector<std::string>{"cmd", "c"});
        calls.push_back("hotkey");
        return 0;
    };
    dependencies.mac_background_drag = [&](const kiseki::cli::MacBackgroundDragOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.window_id == 456);
        REQUIRE(options.has_window_id);
        REQUIRE(options.from_x == 1.0);
        REQUIRE(options.from_y == 2.0);
        REQUIRE(options.to_x == 3.0);
        REQUIRE(options.to_y == 4.0);
        REQUIRE(options.duration_ms == 250);
        REQUIRE(options.steps == 12);
        REQUIRE(options.button == "left");
        REQUIRE(options.modifiers == std::vector<std::string>{"option"});
        calls.push_back("drag");
        return 0;
    };
    dependencies.mac_background_draw = [&](const kiseki::cli::MacBackgroundDrawOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 123);
        REQUIRE(options.window_id == 456);
        REQUIRE(options.path == points_path);
        REQUIRE(options.duration_ms == 80);
        REQUIRE(options.steps == 5);
        REQUIRE(options.stroke_gap_ms == 10);
        REQUIRE(options.max_segments == 24);
        REQUIRE(options.button == "left");
        REQUIRE(options.modifiers == std::vector<std::string>{"shift"});
        calls.push_back("draw");
        return 0;
    };
    dependencies.mac_background_feedback_status = [&](const kiseki::cli::MacBackgroundFeedbackStatusOptions&, kiseki::cli::Io) {
        calls.push_back("feedback-status");
        return 0;
    };
    dependencies.mac_background_feedback_enable = [&](const kiseki::cli::MacBackgroundFeedbackEnableOptions& options, kiseki::cli::Io) {
        REQUIRE_FALSE(options.enabled);
        calls.push_back("feedback-enable");
        return 0;
    };
    dependencies.mac_background_feedback_motion = [&](const kiseki::cli::MacBackgroundFeedbackMotionOptions& options, kiseki::cli::Io) {
        REQUIRE(options.has_start_handle);
        REQUIRE(options.start_handle == 0.25);
        REQUIRE_FALSE(options.has_end_handle);
        REQUIRE(options.has_arc_size);
        REQUIRE(options.arc_size == 0.35);
        REQUIRE(options.has_glide_duration_ms);
        REQUIRE(options.glide_duration_ms == 900.0);
        REQUIRE(options.has_dwell_after_click_ms);
        REQUIRE(options.dwell_after_click_ms == 250.0);
        REQUIRE(options.has_idle_hide_ms);
        REQUIRE(options.idle_hide_ms == 5000.0);
        calls.push_back("feedback-motion");
        return 0;
    };
    dependencies.mac_background_feedback_style = [&](const kiseki::cli::MacBackgroundFeedbackStyleOptions& options, kiseki::cli::Io) {
        REQUIRE_FALSE(options.reset);
        REQUIRE(options.has_gradient_colors);
        REQUIRE(options.gradient_colors == std::vector<std::string>{"#00AAFF", "#22CC88"});
        REQUIRE(options.has_bloom_color);
        REQUIRE(options.bloom_color == "#00AAFF");
        REQUIRE_FALSE(options.has_image_path);
        calls.push_back("feedback-style");
        return 0;
    };
    dependencies.mac_background_feedback_preset = [&](const kiseki::cli::MacBackgroundFeedbackPresetOptions& options, kiseki::cli::Io) {
        REQUIRE(options.name == "natural");
        calls.push_back("feedback-preset");
        return 0;
    };

    REQUIRE(kiseki::cli::run({"background", "cua", "status", "--prompt"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "launch", "--bundle-id", "com.apple.Safari", "--url", "about:blank", "--new-instance", "--arg=--test"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "windows", "--pid", "123", "--on-screen-only"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "state", "--pid", "123", "--window-id", "456", "--output", screenshot_path.string(), "--query", "button"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "screenshot", "--window-id", "456", "--output", screenshot_path.string(), "--format", "jpeg", "--quality", "80"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "click", "--pid", "123", "--window-id", "456", "--x", "10", "--y", "20", "--button", "double", "--modifiers", "cmd+shift"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "text", "--pid", "123", "--window-id", "456", "--element-index", "7", "--snapshot-id", "s00000007", "--file", text_path.string(), "--delay-ms", "15"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "key", "--pid", "123", "--window-id", "456", "--key", "return", "--modifiers", "cmd"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "hotkey", "--pid", "123", "--window-id", "456", "--keys", "cmd+c"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "drag", "--pid", "123", "--window-id", "456", "--from-x", "1", "--from-y", "2", "--to-x", "3", "--to-y", "4", "--duration-ms", "250", "--steps", "12", "--button", "left", "--modifiers", "option"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "draw", "--pid", "123", "--window-id", "456", "--file", points_path.string(), "--duration-ms", "80", "--steps", "5", "--stroke-gap-ms", "10", "--max-segments", "24", "--button", "left", "--modifiers", "shift"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "feedback", "status"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "feedback", "enable", "--enabled", "false"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "feedback", "motion", "--start-handle", "0.25", "--arc-size", "0.35", "--glide-duration-ms", "900", "--dwell-after-click-ms", "250", "--idle-hide-ms", "5000"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "feedback", "style", "--gradient-colors", "#00AAFF,#22CC88", "--bloom-color", "#00AAFF"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "cua", "feedback", "preset", "--name", "natural"}, config_path, kiseki::cli::Io{out, err}, dependencies) == 0);

    REQUIRE(calls == std::vector<std::string>{
        "status",
        "launch",
        "windows",
        "state",
        "screenshot",
        "click",
        "text",
        "key",
        "hotkey",
        "drag",
        "draw",
        "feedback-status",
        "feedback-enable",
        "feedback-motion",
        "feedback-style",
        "feedback-preset"});
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("background cua command routes to injected CUA backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.mac_background_windows = [&](const kiseki::cli::MacBackgroundWindowsOptions& options, kiseki::cli::Io) {
        REQUIRE(options.pid == 789);
        REQUIRE(options.has_pid);
        called = true;
        return 0;
    };

    REQUIRE(kiseki::cli::run(
                {"background", "cua", "windows", "--pid", "789"},
                config_path,
                kiseki::cli::Io{out, err},
                dependencies) == 0);
    REQUIRE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("input mouse command requires complete absolute coordinates") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"input", "mouse", "--x", "640"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 2);
    REQUIRE_FALSE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().find("requires both --x and --y") != std::string::npos);
}

TEST_CASE("input mouse command requires coordinates when absolute flag is present") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions&, kiseki::cli::Io) {
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"input", "mouse", "--absolute"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 2);
    REQUIRE_FALSE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().find("requires both --x and --y") != std::string::npos);
}

TEST_CASE("input text command reads utf8 text from file") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto text_path = temp.file("input.txt");
    write_text(text_path, "WSADFGHJKL, \xE4\xBD\xA0\xE5\xA5\xBD");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_text = [&](const kiseki::cli::InputTextOptions& options, kiseki::cli::Io) {
        REQUIRE(options.text == "WSADFGHJKL, \xE4\xBD\xA0\xE5\xA5\xBD");
        REQUIRE(options.text_file == text_path);
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"input", "text", "--file", text_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("macro validate accepts supported step sequence") {
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto macro_path = temp.file("macro.json");
    const auto points_path = temp.file("points.txt");
    write_text(points_path, "10 20\n30 40\n");
    write_text(macro_path,
               R"({
  "name": "paint-demo",
  "steps": [
    {"type": "combo", "keys": "win+r", "backend": "system"},
    {"type": "text", "text": "mspaint.exe"},
    {"type": "key", "key": "enter", "backend": "system"},
    {"type": "sleep", "ms": 10},
    {"type": "mouse", "x": 640, "y": 360, "click": "left", "backend": "system"},
    {"type": "drag", "file": ")" +
                   points_path.generic_string() + R"(", "backend": "system"},
    {"type": "screenshot", "output": "paint.bmp"}
  ]
})");

    const auto result = run_cli({"macro", "validate", "--file", macro_path.string()}, config_path);

    REQUIRE(result.code == 0);
    REQUIRE(result.out == "macro is valid\n");
    REQUIRE(result.err.empty());
}

TEST_CASE("macro run executes steps through injected dependencies") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto macro_path = temp.file("macro.json");
    const auto text_path = temp.file("text.txt");
    const auto points_path = temp.file("points.txt");
    const auto screenshot_path = temp.file("macro.bmp");
    write_text(text_path, "WSADFGHJKL, \xE4\xBD\xA0\xE5\xA5\xBD");
    write_text(points_path, "10 20\n30 40\n");
    write_text(
        macro_path,
        R"({
  "steps": [
    {"type": "combo", "keys": "win+r", "backend": "system"},
    {"type": "text", "file": ")" + text_path.generic_string() + R"("},
    {"type": "key", "key": "enter", "backend": "system"},
    {"type": "mouse", "x": 640, "y": 360, "click": "left-down", "backend": "system"},
    {"type": "drag", "file": ")" + points_path.generic_string() + R"(", "backend": "system"},
    {"type": "screenshot", "output": ")" + screenshot_path.generic_string() + R"("}
  ]
})");
    std::vector<std::string> calls;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_combo = [&](const kiseki::cli::InputComboOptions& options, kiseki::cli::Io) {
        REQUIRE(options.keys == "win+r");
        REQUIRE(options.backend == "system");
        calls.push_back("combo");
        return 0;
    };
    dependencies.input_text = [&](const kiseki::cli::InputTextOptions& options, kiseki::cli::Io) {
        REQUIRE(options.text == "WSADFGHJKL, \xE4\xBD\xA0\xE5\xA5\xBD");
        REQUIRE(options.text_file == text_path);
        calls.push_back("text");
        return 0;
    };
    dependencies.input_key = [&](const kiseki::cli::InputKeyOptions& options, kiseki::cli::Io) {
        REQUIRE(options.key == "enter");
        REQUIRE(options.backend == "system");
        calls.push_back("key");
        return 0;
    };
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions &options, kiseki::cli::Io) {
        if (options.cleanup_only) {
            REQUIRE(options.click == "left-up");
            REQUIRE_FALSE(options.absolute);
            calls.push_back("cleanup");
            return 0;
        }
        REQUIRE(options.x == 640);
        REQUIRE(options.y == 360);
        REQUIRE(options.absolute);
        REQUIRE(options.click == "left-down");
        REQUIRE(options.backend == "system");
        calls.push_back("mouse");
        return 0;
    };
    dependencies.input_drag = [&](const kiseki::cli::InputDragOptions& options, kiseki::cli::Io) {
        REQUIRE(options.path == points_path);
        REQUIRE(options.backend == "system");
        REQUIRE(options.step_delay_ms == 2);
        REQUIRE(options.start_hold_ms == 0);
        REQUIRE(options.end_hold_ms == 0);
        calls.push_back("drag");
        return 0;
    };
    dependencies.input_background_drag = [&](const kiseki::cli::BackgroundDragOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Paint");
        REQUIRE(options.path == points_path);
        calls.push_back("background-drag");
        return 0;
    };
    dependencies.capture_desktop = [&](const kiseki::cli::ScreenshotDesktopOptions& options, kiseki::cli::Io) {
        REQUIRE(options.output_path == screenshot_path);
        calls.push_back("screenshot");
        return 0;
    };

    const int code = kiseki::cli::run(
        {"macro", "run", "--file", macro_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(calls == std::vector<std::string>{"combo", "text", "key", "mouse", "drag", "screenshot", "cleanup"});
    REQUIRE(out.str() == "macro completed 6 steps\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("macro run supports background drag steps") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto macro_path = temp.file("macro.json");
    const auto points_path = temp.file("points.txt");
    write_text(points_path, "10 20\n30 40\n");
    write_text(
        macro_path,
        R"({
  "steps": [
    {"type": "background-drag", "targetTitle": "Paint", "file": ")" + points_path.generic_string() + R"("}
  ]
})");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_background_drag = [&](const kiseki::cli::BackgroundDragOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title == "Paint");
        REQUIRE(options.target.pid == 0);
        REQUIRE(options.target.window_id.empty());
        REQUIRE(options.path == points_path);
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"macro", "run", "--file", macro_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "macro completed 1 steps\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("macro run supports background screenshot steps") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto macro_path = temp.file("macro.json");
    const auto output_path = temp.file("paint-background.bmp");
    write_text(
        macro_path,
        R"({
  "steps": [
    {"type": "background-screenshot", "targetWindowId": "0x123", "output": ")" + output_path.generic_string() + R"("}
  ]
})");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.capture_background_window = [&](const kiseki::cli::ScreenshotBackgroundWindowOptions& options, kiseki::cli::Io) {
        REQUIRE(options.target.title.empty());
        REQUIRE(options.target.pid == 0);
        REQUIRE(options.target.window_id == "0x123");
        REQUIRE(options.output_path == output_path);
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"macro", "run", "--file", macro_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "macro completed 1 steps\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("macro run stops when a step fails") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto macro_path = temp.file("macro.json");
    write_text(
        macro_path,
        R"({
  "steps": [
    {"type": "key", "key": "enter", "backend": "system"},
    {"type": "text", "text": "unreached"}
  ]
})");
    bool text_called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.input_key = [&](const kiseki::cli::InputKeyOptions&, kiseki::cli::Io io) {
        io.err << "input failed\n";
        return 2;
    };
    dependencies.input_text = [&](const kiseki::cli::InputTextOptions&, kiseki::cli::Io) {
        text_called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {"macro", "run", "--file", macro_path.string()},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 2);
    REQUIRE_FALSE(text_called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().find("macro step 1 failed") != std::string::npos);
    REQUIRE(err.str().find("input failed") != std::string::npos);
}

TEST_CASE("macro validate rejects malformed steps") {
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto macro_path = temp.file("bad-macro.json");
    write_text(macro_path, R"({"steps":[{"type":"mouse","x":640}]})");

    const auto result = run_cli({"macro", "validate", "--file", macro_path.string()}, config_path);

    REQUIRE(result.code == 2);
    REQUIRE(result.out.empty());
    REQUIRE(result.err.find("mouse step requires both x and y") != std::string::npos);
}

TEST_CASE("macro validation rejects invalid background targets, image extensions and mouse options") {
    const TempConfigDirectory temp;
    const auto macro = temp.file("bad-options.json");
    for (const auto* step : {
             R"({"type":"background-screenshot","output":"screen.png"})",
             R"({"type":"screenshot","output":"frame.jpg"})",
             R"({"type":"background-mouse","targetPid":7,"x":1,"y":2,"heldButtons":"invalid"})",
             R"({"type":"mouse","x":20,"y":30,"absolute":false,"click":"left"})"}) {
        write_text(macro, std::string{R"({"steps":[)"} + step + "]}");
        const auto result = run_cli({"macro", "validate", "--file", macro.string()}, temp.file("config.json"));
        REQUIRE(result.code == 2);
        REQUIRE_FALSE(result.err.empty());
    }
}

TEST_CASE("teach record refuses an output directory that already holds a file it would write") {
    const TempConfigDirectory temp;
    const auto dir = temp.file("session");
    std::filesystem::create_directories(dir / "keyframes");
    write_text(dir / "SKILL.md", "mine");
    const auto result = run_cli({"teach", "record", "--output", dir.string(), "--state-file", temp.file("state.json").string()},
                                temp.file("config.json"));
    REQUIRE(result.code != 0);
    REQUIRE(result.err.find("SKILL.md") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(temp.file("state.json")));
    std::ifstream file{dir / "SKILL.md"};
    REQUIRE(std::string{std::istreambuf_iterator<char>{file}, {}} == "mine");
}

TEST_CASE("teach annotate checks sparse frame and event IDs before replacing the file") {
    const TempConfigDirectory temp;
    const auto dir = temp.file("session");
    std::filesystem::create_directories(dir);
    write_text(dir / "frames.json", R"({"frames":[{"index":7}]})");
    write_text(dir / "events.jsonl", R"({"index":12})");
    const auto annotate = [&](std::string field, std::string index) {
        return run_cli({"teach", "annotate", "--session", dir.string(), field, index, "--text", "note"},
                       temp.file("config.json"));
    };
    REQUIRE(annotate("--frame-index", "7").code == 0);
    REQUIRE(annotate("--event-index", "12").code == 0);
    REQUIRE(annotate("--frame-index", "0").code != 0);
    REQUIRE(annotate("--event-index", "0").code != 0);
    std::ifstream file{dir / "annotations.json"};
    const auto entries = nlohmann::json::parse(file).at("annotations");
    REQUIRE(entries.size() == 2);
    REQUIRE(entries[0]["frameIndex"] == 7);
    REQUIRE(entries[1]["eventIndex"] == 12);

    std::filesystem::remove(dir / "frames.json"); // written when the recording finishes
    const auto unfinished = annotate("--frame-index", "7");
    REQUIRE(unfinished.code != 0);
    REQUIRE(unfinished.err.find("frames.json; annotate a finished recording") != std::string::npos);
}

TEST_CASE("teach annotate follows manifest paths for frames, events and annotations") {
    const TempConfigDirectory temp;
    const auto dir = temp.file("session");
    std::filesystem::create_directories(dir / "data");
    write_text(dir / "manifest.json", R"({"framesFile":"data/f.json","eventsFile":"data/e.jsonl","annotationsFile":"data/a.json"})");
    write_text(dir / "data/f.json", R"({"frames":[{"index":0}]})");
    write_text(dir / "data/e.jsonl", R"({"index":12})");
    const auto annotate = [&]() {
        return run_cli({"teach", "annotate", "--session", dir.string(), "--frame-index", "0",
                        "--event-index", "12", "--text", "note"}, temp.file("config.json"));
    };
    REQUIRE(annotate().code == 0);
    const auto saved = nlohmann::json::parse(std::ifstream{dir / "data/a.json"});
    REQUIRE(saved.at("annotations").at(0).at("eventIndex") == 12);
    REQUIRE_FALSE(std::filesystem::exists(dir / "annotations.json"));

    write_text(dir / "manifest.json", R"({"framesFile":"data/f.json","eventsFile":"data/e.jsonl","annotationsFile":"../outside.json"})");
    REQUIRE(annotate().code != 0);
    REQUIRE_FALSE(std::filesystem::exists(temp.file("outside.json")));
}

TEST_CASE("teach record passes teaching bundle options to backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto output_dir = temp.file("teach-session");
    const auto text_path = temp.file("instruction.txt");
    const auto video_path = temp.file("preview.webm");
    const auto audio_path = temp.file("note.wav");
    const auto transcript_path = temp.file("transcript.json");
    const auto state_path = temp.file("teach-state.json");
    const auto stop_path = temp.file("teach-stop.json");
    write_text(text_path, "Use the menu, then click Save.");
    write_text(video_path, "fake video bytes");
    write_text(audio_path, "fake audio bytes");
    write_text(transcript_path, "{}");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.teach_record = [&](const kiseki::cli::TeachRecordOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.output_directory == output_dir);
        REQUIRE(options.text == "Use the menu, then click Save.");
        REQUIRE(options.text_file == text_path);
        REQUIRE(options.video_file == video_path);
        REQUIRE(options.audio_file == audio_path);
        REQUIRE(options.transcript_file == transcript_path);
        REQUIRE(options.state_file == state_path);
        REQUIRE(options.stop_file == stop_path);
        REQUIRE(options.duration_ms == 2500);
        REQUIRE(options.frame_interval_ms == 500);
        REQUIRE(options.event_poll_ms == 20);
        REQUIRE(options.stop_timeout_ms == 1200);
        REQUIRE(options.video_keyframe_interval_ms == 1500);
        REQUIRE(options.video_keyframe_max == 12);
        REQUIRE(options.worker);
        REQUIRE(options.no_video_keyframes);
        REQUIRE(options.title == "save-flow");
        called = true;
        io.out << "teach record ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {
            "teach", "record",
            "--output", output_dir.string(),
            "--duration-ms", "2500",
            "--frame-interval-ms", "500",
            "--event-poll-ms", "20",
            "--stop-timeout-ms", "1200",
            "--video-keyframe-interval-ms", "1500",
            "--video-keyframe-max", "12",
            "--no-video-keyframes",
            "--worker",
            "--state-file", state_path.string(),
            "--stop-file", stop_path.string(),
            "--title", "save-flow",
            "--text-file", text_path.string(),
            "--video-file", video_path.string(),
            "--audio-file", audio_path.string(),
            "--transcript-file", transcript_path.string(),
        },
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "teach record ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("teach record can toggle without an explicit output directory") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.teach_record = [&](const kiseki::cli::TeachRecordOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.output_directory.empty());
        REQUIRE(options.duration_ms == 0);
        REQUIRE(options.frame_interval_ms == 500);
        REQUIRE(options.event_poll_ms == 25);
        REQUIRE(options.stop_timeout_ms == 30000);
        REQUIRE(options.video_keyframe_interval_ms == 2000);
        REQUIRE(options.video_keyframe_max == 80);
        REQUIRE_FALSE(options.worker);
        called = true;
        io.out << "teach toggle ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {"teach", "record"},
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "teach toggle ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("teach annotate targets a frame or event") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto session_dir = temp.file("teach-session");
    const auto text_path = temp.file("annotation.txt");
    write_text(text_path, "This frame shows the expected confirmation.");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.teach_annotate = [&](const kiseki::cli::TeachAnnotateOptions& options, kiseki::cli::Io) {
        REQUIRE(options.session_directory == session_dir);
        REQUIRE(options.frame_index == 3);
        REQUIRE(options.event_index == 12);
        REQUIRE(options.has_frame_index);
        REQUIRE(options.has_event_index);
        REQUIRE(options.text == "This frame shows the expected confirmation.");
        called = true;
        return 0;
    };

    const int code = kiseki::cli::run(
        {
            "teach", "annotate",
            "--session", session_dir.string(),
            "--frame-index", "3",
            "--event-index", "12",
            "--file", text_path.string(),
        },
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str().empty());
    REQUIRE(err.str().empty());
}

TEST_CASE("teach transcribe passes faster-whisper paths to backend") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");
    const auto audio_path = temp.file("note.wav");
    const auto output_path = temp.file("transcript.json");
    const auto model_path = temp.file("faster-whisper-large-v3");
    const auto script_path = temp.file("teach_transcribe.py");
    bool called = false;

    kiseki::cli::Dependencies dependencies;
    dependencies.teach_transcribe = [&](const kiseki::cli::TeachTranscribeOptions& options, kiseki::cli::Io io) {
        REQUIRE(options.audio_file == audio_path);
        REQUIRE(options.output_path == output_path);
        REQUIRE(options.model_path == model_path);
        REQUIRE(options.script_path == script_path);
        REQUIRE(options.model_id == "Systran/faster-whisper-large-v3");
        REQUIRE(options.language == "zh");
        REQUIRE(options.device == "cpu");
        REQUIRE(options.compute_type == "int8");
        called = true;
        io.out << "transcribe ok\n";
        return 0;
    };

    const int code = kiseki::cli::run(
        {
            "teach", "transcribe",
            "--audio-file", audio_path.string(),
            "--output", output_path.string(),
            "--model", model_path.string(),
            "--script", script_path.string(),
            "--model-id", "Systran/faster-whisper-large-v3",
            "--language", "zh",
            "--device", "cpu",
            "--compute-type", "int8",
        },
        config_path,
        kiseki::cli::Io{out, err},
        dependencies);

    REQUIRE(code == 0);
    REQUIRE(called);
    REQUIRE(out.str() == "transcribe ok\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("daemon once sends configured heartbeat notification") {
    std::ostringstream out;
    std::ostringstream err;
    const TempConfigDirectory temp;
    const auto config_path = temp.file("config.json");

    kiseki::cli::Dependencies dependencies;
    dependencies.run_daemon = [&](const kiseki::cli::DaemonOptions& options,
                                  const std::filesystem::path& path,
                                  kiseki::cli::Io io) {
        REQUIRE(options.once);
        REQUIRE(path == config_path);
        io.out << "daemon once\n";
        return 0;
    };

    const int code = kiseki::cli::run({"daemon", "run", "--once"}, config_path, kiseki::cli::Io{out, err}, dependencies);

    REQUIRE(code == 0);
    REQUIRE(out.str() == "daemon once\n");
    REQUIRE(err.str().empty());
}

TEST_CASE("sequence preflights all input files before any input") {
    const TempConfigDirectory temp;
    const auto path = temp.file("sequence.json");
    write_text(path, R"({"steps":[{"type":"mouse","click":"left-down"},{"type":"text","file":")" +
                         temp.file("missing.txt").generic_string() + R"("}]})");
    int calls = 0;
    kiseki::cli::Dependencies dependencies;
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions &, kiseki::cli::Io) {
        ++calls;
        return 0;
    };
    std::ostringstream out, err;
    REQUIRE(kiseki::cli::run({"input", "sequence", "--file", path.string()}, temp.file("config.json"), {out, err},
                             dependencies) == 2);
    REQUIRE(calls == 0);
    REQUIRE(err.str().find("failed to open") != std::string::npos);
}

TEST_CASE("sequence releases acquired inputs in reverse order after backend failure") {
    const TempConfigDirectory temp;
    const auto path = temp.file("sequence.json");
    write_text(
        path,
        R"({"steps":[{"type":"key","key":"shift","action":"down"},{"type":"mouse","click":"left-down"},{"type":"text","text":"fail"}]})");
    std::vector<std::string> calls;
    kiseki::cli::Dependencies dependencies;
    dependencies.input_key = [&](const kiseki::cli::InputKeyOptions &o, kiseki::cli::Io) {
        calls.push_back("key-" + o.action);
        if (o.action == "up")
            REQUIRE(o.cleanup_only);
        return 0;
    };
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions &o, kiseki::cli::Io) {
        calls.push_back(o.click);
        if (o.click == "left-up") {
            REQUIRE(o.cleanup_only);
            return 7;
        }
        return 0;
    };
    dependencies.input_text = [&](const kiseki::cli::InputTextOptions &, kiseki::cli::Io) { return 9; };
    std::ostringstream out, err;
    REQUIRE(kiseki::cli::run({"input", "sequence", "--file", path.string()}, temp.file("config.json"), {out, err},
                             dependencies) == 9);
    REQUIRE(calls == std::vector<std::string>{"key-down", "left-down", "left-up", "key-up"});
    REQUIRE(err.str().find("cleanup left-down failed") != std::string::npos);
}

TEST_CASE("sequence cancellation unwinds held inputs") {
    const TempConfigDirectory temp;
    const auto path = temp.file("sequence.json");
    write_text(path, R"({"steps":[{"type":"key","key":"space","action":"down"},{"type":"sleep","ms":100000}]})");
    std::vector<std::string> calls;
    kiseki::cli::Dependencies dependencies;
    dependencies.input_key = [&](const kiseki::cli::InputKeyOptions &o, kiseki::cli::Io) {
        calls.push_back(o.action);
        if (o.action == "down")
            kiseki::platform::input::request_input_cancel();
        return 0;
    };
    std::ostringstream out, err;
    REQUIRE(kiseki::cli::run({"input", "sequence", "--file", path.string()}, temp.file("config.json"), {out, err},
                             dependencies) == 2);
    REQUIRE(calls == std::vector<std::string>{"down", "up"});
    REQUIRE(err.str().find("cancelled") != std::string::npos);
}

TEST_CASE("background sequence retains the acquired binding across movement and cleanup") {
    const TempConfigDirectory temp;
    const auto path = temp.file("sequence.json");
    write_text(path, R"({"steps":[
        {"type":"background-mouse","targetTitle":"original title","x":10,"y":20,"click":"left-down"},
        {"type":"background-mouse","targetTitle":"original title","x":30,"y":40},
        {"type":"text","text":"failure after title changed"}]})");
    kiseki::cli::Dependencies dependencies;
    std::shared_ptr<kiseki::platform::input::BackgroundMouseBinding> acquired;
    std::vector<std::string> calls;
    dependencies.input_background_mouse = [&](const kiseki::cli::BackgroundMouseOptions &o, kiseki::cli::Io) {
        REQUIRE(o.binding);
        calls.push_back(o.click);
        if (o.click == "left-down") {
            acquired = o.binding;
            acquired->window_id = "101";
            acquired->receiver_window_id = "102";
            acquired->buttons.insert("left");
        } else {
            REQUIRE(o.binding == acquired);
            REQUIRE(o.binding->window_id == "101");
            REQUIRE(o.binding->receiver_window_id == "102");
            if (o.click == "left-up") {
                REQUIRE(o.cleanup_only);
                acquired->buttons.erase("left");
            }
        }
        return 0;
    };
    dependencies.input_text = [](const auto &, auto) { return 9; };
    std::ostringstream out, err;
    REQUIRE(kiseki::cli::run({"input", "sequence", "--file", path.string()}, temp.file("config.json"), {out, err},
                             dependencies) == 9);
    REQUIRE(calls == std::vector<std::string>{"left-down", "none", "left-up"});
    REQUIRE(acquired->buttons.empty());
}

TEST_CASE("background sequence rebinds after explicit up and preserves cleanup failures") {
    const TempConfigDirectory temp;
    const auto path = temp.file("sequence.json");
    write_text(path, R"({"steps":[
        {"type":"background-mouse","targetTitle":"document","x":10,"y":20,"click":"left-down"},
        {"type":"background-mouse","targetTitle":"document","x":20,"y":30,"click":"left-up"},
        {"type":"background-mouse","targetTitle":"document","x":10,"y":20,"click":"left-down"}]})");
    kiseki::cli::Dependencies dependencies;
    std::vector<std::shared_ptr<kiseki::platform::input::BackgroundMouseBinding>> bindings;
    int attempted_releases = 0;
    dependencies.input_background_mouse = [&](const kiseki::cli::BackgroundMouseOptions &o, kiseki::cli::Io) {
        REQUIRE(o.binding);
        if (o.click == "left-down") {
            bindings.push_back(o.binding);
            o.binding->buttons.insert("left");
        } else if (!o.cleanup_only) {
            REQUIRE(o.binding == bindings.front());
            o.binding->buttons.erase("left");
        } else if (!o.binding->buttons.empty()) {
            ++attempted_releases;
            return 7;
        }
        return 0;
    };
    std::ostringstream out, err;
    REQUIRE(kiseki::cli::run({"input", "sequence", "--file", path.string()}, temp.file("config.json"), {out, err},
                             dependencies) == 7);
    REQUIRE(bindings.size() == 2);
    REQUIRE(bindings[0] != bindings[1]);
    REQUIRE(attempted_releases == 1);
    REQUIRE(err.str().find("cleanup left-down failed") != std::string::npos);
}

TEST_CASE("macro passes drag timing points modifiers and mouse precision options") {
    const TempConfigDirectory temp;
    const auto path = temp.file("sequence.json"), points = temp.file("points.txt");
    write_text(points, "10 20 0\n30 40 125\n50 60 300\n");
    write_text(
        path,
        R"({"steps":[{"type":"drag","file":")" + points.generic_string() +
            R"(","button":"right","modifiers":"ctrl+shift","stepDelayMs":30,"startHoldMs":200,"endHoldMs":400},{"type":"mouse","click":"x1","clickCount":3,"clickIntervalMs":80,"holdMs":45,"wheel":30,"hwheel":-15},{"type":"key","key":"left","holdMs":90}]})");
    int calls = 0;
    kiseki::cli::Dependencies dependencies;
    dependencies.input_drag = [&](const kiseki::cli::InputDragOptions &o, kiseki::cli::Io) {
        REQUIRE(o.step_delay_ms == 30);
        REQUIRE(o.start_hold_ms == 200);
        REQUIRE(o.end_hold_ms == 400);
        REQUIRE(o.button == "right");
        REQUIRE(o.modifiers == "ctrl+shift");
        REQUIRE(o.points.size() == 3);
        REQUIRE(o.points[2].time_ms == 300);
        ++calls;
        return 0;
    };
    dependencies.input_mouse = [&](const kiseki::cli::InputMouseOptions &o, kiseki::cli::Io) {
        REQUIRE(o.click == "x1");
        REQUIRE(o.click_count == 3);
        REQUIRE(o.click_interval_ms == 80);
        REQUIRE(o.hold_ms == 45);
        REQUIRE(o.wheel == 30);
        REQUIRE(o.hwheel == -15);
        ++calls;
        return 0;
    };
    dependencies.input_key = [&](const kiseki::cli::InputKeyOptions &o, kiseki::cli::Io) {
        REQUIRE(o.hold_ms == 90);
        ++calls;
        return 0;
    };
    std::ostringstream out, err;
    REQUIRE(kiseki::cli::run({"input", "sequence", "--file", path.string()}, temp.file("config.json"), {out, err},
                             dependencies) == 0);
    REQUIRE(calls == 3);
}

TEST_CASE("macro rejects unknown fields invalid values and malformed path timing") {
    const TempConfigDirectory temp;
    const auto path = temp.file("sequence.json"), points = temp.file("points.txt");
    for (const auto *step : {R"({"type":"key","key":"a","holdMS":100})", R"({"type":"key","key":"not-a-key"})",
                             R"({"type":"mouse","click":"oops"})", R"({"type":"mouse","wheel":4294967297})",
                             R"({"type":"mouse","clickCount":0})", R"({"type":"key","key":"a","atMs":-2})"}) {
        write_text(path, std::string{"{\"steps\":["} + step + "]}");
        REQUIRE(run_cli({"macro", "validate", "--file", path.string()}, temp.file("config.json")).code == 2);
    }
    for (const auto *content :
         {"10 20 0\n30 40 -1\n", "10 20 0\n30 40\n", "10 20 100\n30 40 50\n", "10 20 0 extra\n30 40 200\n"}) {
        write_text(points, content);
        write_text(path, R"({"steps":[{"type":"drag","file":")" + points.generic_string() + R"("}]})");
        REQUIRE(run_cli({"macro", "validate", "--file", path.string()}, temp.file("config.json")).code == 2);
    }
}

TEST_CASE("CUA modern feature families preserve provider requests and CLI argument arrays") {
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    std::vector<kiseki::cli::CuaControlOptions> calls;
    dependencies.cua_control = [&](const kiseki::cli::CuaControlOptions& value, kiseki::cli::Io) { calls.push_back(value); return 0; };
    const auto run = [&](std::vector<std::string> args) { return kiseki::cli::run(args, "unused-cua.json", {out,err}, dependencies); };
    REQUIRE(run({"background","cua","browser","state","--json",R"({"snapshot_format":"semantic_v2","continuation":"bc-next"})"}) == 0);
    REQUIRE(calls.back().tool == "get_browser_state");
    REQUIRE(calls.back().default_session);
    REQUIRE(nlohmann::json::parse(calls.back().json_arguments)["continuation"] == "bc-next");
    REQUIRE(run({"background","cua","visual-regions","--json",R"({"capture_id":"capture-1"})"}) == 0);
    REQUIRE(calls.back().tool == "parse_visual_regions");
    REQUIRE(calls.back().default_session);
    REQUIRE(run({"background","cua","theme","--json",R"({"theme_id":"cua.default"})"}) == 0);
    REQUIRE(calls.back().tool == "set_agent_cursor_theme");
    REQUIRE(run({"background","cua","session","start"}) == 0);
    REQUIRE(calls.back().tool == "start_session");
    REQUIRE(run({"background","cua","recording","--","render","path with spaces","out.mp4","--no-zoom"}) == 0);
    REQUIRE(calls.back().driver_arguments == std::vector<std::string>{"recording","render","path with spaces","out.mp4","--no-zoom"});
    REQUIRE(run({"background","cua","extension","--","list","--json"}) == 0);
    REQUIRE(calls.back().driver_arguments == std::vector<std::string>{"extension","list","--json"});
}

TEST_CASE("CUA 0.37 and 0.38 provider tools are reachable by name and by forwarded driver commands") {
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    std::vector<kiseki::cli::CuaControlOptions> calls;
    dependencies.cua_control = [&](const kiseki::cli::CuaControlOptions& value, kiseki::cli::Io) { calls.push_back(value); return 0; };
    const auto run = [&](std::vector<std::string> args) { return kiseki::cli::run(args, "unused-cua.json", {out,err}, dependencies); };
    REQUIRE(run({"background","cua","browser","select","--json",R"({"target_id":"t","tab_id":"b","ref":"r1","value":"two"})"}) == 0);
    REQUIRE(calls.back().tool == "browser_select");
    REQUIRE(calls.back().default_session);
    REQUIRE(nlohmann::json::parse(calls.back().json_arguments)["value"] == "two");
    REQUIRE(run({"background","cua","guide","--json",R"({"topic":"browsers"})"}) == 0);
    REQUIRE(calls.back().tool == "get_guide");
    REQUIRE_FALSE(calls.back().default_session);
    REQUIRE(run({"background","cua","health"}) == 0);
    REQUIRE(calls.back().tool == "health_report");
    REQUIRE_FALSE(calls.back().default_session);
    for (const char* family : {"skills", "history", "perception", "cursor", "config"}) {
        REQUIRE(run({"background","cua",family,"--","status","--json"}) == 0);
        REQUIRE(calls.back().operation == "driver");
        REQUIRE(calls.back().driver_arguments == std::vector<std::string>{family,"status","--json"});
    }
    REQUIRE(run({"background","cua","cursor","--","motion","--style","comet"}) == 0);
    REQUIRE(calls.back().driver_arguments == std::vector<std::string>{"cursor","motion","--style","comet"});
}

TEST_CASE("CUA convenience CLI retains new provider JSON without losing existing identity") {
    std::ostringstream out,err;
    kiseki::cli::Dependencies dependencies;
    dependencies.mac_background_click = [&](const kiseki::cli::MacBackgroundClickOptions& value, kiseki::cli::Io) {
        REQUIRE(value.pid == 42);
        REQUIRE(value.has_xy);
        REQUIRE(nlohmann::json::parse(value.provider_json)["capture_id"] == "cap-1");
        return 0;
    };
    REQUIRE(kiseki::cli::run({"background","cua","click","--pid","42","--x","1","--y","2","--provider-json",R"({"capture_id":"cap-1","delivery_mode":"background"})"},
        "unused-cua.json", {out,err}, dependencies) == 0);
}

TEST_CASE("CUA 0.49 CLI options reach the bridge only when given") {
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    std::vector<std::string> calls;
    kiseki::cli::MacBackgroundStateOptions state;
    dependencies.mac_background_state = [&](const kiseki::cli::MacBackgroundStateOptions& value, kiseki::cli::Io) { state = value; calls.push_back("state"); return 0; };
    kiseki::cli::MacBackgroundScreenshotOptions screenshot;
    dependencies.mac_background_screenshot = [&](const kiseki::cli::MacBackgroundScreenshotOptions& value, kiseki::cli::Io) { screenshot = value; calls.push_back("screenshot"); return 0; };
    kiseki::cli::MacBackgroundTextOptions text;
    dependencies.mac_background_text = [&](const kiseki::cli::MacBackgroundTextOptions& value, kiseki::cli::Io) { text = value; calls.push_back("text"); return 0; };
    kiseki::cli::MacBackgroundHotkeyOptions hotkey;
    dependencies.mac_background_hotkey = [&](const kiseki::cli::MacBackgroundHotkeyOptions& value, kiseki::cli::Io) { hotkey = value; calls.push_back("hotkey"); return 0; };
    kiseki::cli::MacBackgroundClickOptions click;
    dependencies.mac_background_click = [&](const kiseki::cli::MacBackgroundClickOptions& value, kiseki::cli::Io) { click = value; calls.push_back("click"); return 0; };
    std::vector<bool> enabled;
    dependencies.mac_background_feedback_enable = [&](const kiseki::cli::MacBackgroundFeedbackEnableOptions& value, kiseki::cli::Io) { enabled.push_back(value.enabled); return 0; };
    kiseki::cli::MacBackgroundFeedbackMotionOptions motion;
    dependencies.mac_background_feedback_motion = [&](const kiseki::cli::MacBackgroundFeedbackMotionOptions& value, kiseki::cli::Io) { motion = value; calls.push_back("motion"); return 0; };
    kiseki::cli::MacBackgroundLaunchOptions launch;
    dependencies.mac_background_launch = [&](const kiseki::cli::MacBackgroundLaunchOptions& value, kiseki::cli::Io) { launch = value; calls.push_back("launch"); return 0; };
    kiseki::cli::MacBackgroundWindowsOptions windows;
    dependencies.mac_background_windows = [&](const kiseki::cli::MacBackgroundWindowsOptions& value, kiseki::cli::Io) { windows = value; calls.push_back("windows"); return 0; };
    std::vector<kiseki::cli::CuaControlOptions> controls;
    dependencies.cua_control = [&](const kiseki::cli::CuaControlOptions& value, kiseki::cli::Io) { controls.push_back(value); return 0; };
    const auto run = [&](std::vector<std::string> args) { return kiseki::cli::run(args, "unused-cua.json", {out, err}, dependencies); };

    REQUIRE(run({"background","cua","state","--pid","1","--window-id","2"}) == 0);
    REQUIRE_FALSE(state.max_elements.has_value());
    REQUIRE_FALSE(state.max_image_dimension.has_value());
    REQUIRE(run({"background","cua","state","--pid","1","--window-id","2","--max-elements","900","--max-depth","9","--timeout-ms","5000",
        "--max-image-dimension","0","--tree-format","elements","--since","latest","--full-output","--verbose"}) == 0);
    REQUIRE(state.max_elements == 900);
    REQUIRE(state.max_depth == 9);
    REQUIRE(state.timeout_ms == 5000);
    REQUIRE(state.max_image_dimension == 0);
    REQUIRE(state.tree_format == "elements");
    REQUIRE(state.since == "latest");
    REQUIRE(state.full_output);
    REQUIRE(state.verbose);

    REQUIRE(run({"background","cua","screenshot","--window-id","2","--pid","1","--output","w.jpg","--quality","70","--max-image-dimension","0"}) == 0);
    REQUIRE(screenshot.pid == 1);
    REQUIRE(screenshot.format.empty());
    REQUIRE(screenshot.quality == 70);
    REQUIRE(screenshot.max_image_dimension == 0);

    REQUIRE(run({"background","cua","text","--pid","1","--text","x"}) == 0);
    REQUIRE_FALSE(text.delay_ms.has_value());
    REQUIRE(run({"background","cua","text","--pid","1","--text","x","--delivery-mode","foreground"}) == 0);
    REQUIRE(nlohmann::json::parse(text.provider_json)["delivery_mode"] == "foreground");

    REQUIRE(run({"background","cua","hotkey","--pid","1","--keys","ctrl+end","--element-index","0","--snapshot-id","s00000001"}) == 0);
    REQUIRE(hotkey.has_element_index);
    REQUIRE(hotkey.snapshot_id == "s00000001");
    REQUIRE(run({"background","cua","click","--pid","1","--element-token","s00000001:4"}) == 0);
    REQUIRE(click.element_token == "s00000001:4");

    REQUIRE(run({"background","cua","feedback","enable"}) == 0);
    REQUIRE(run({"background","cua","feedback","disable"}) == 0);
    REQUIRE(enabled == std::vector<bool>{true, false});
    REQUIRE(run({"background","cua","feedback","motion","--style","comet_swoop","--timing","fitts","--turn-radius","40","--effect","trail=on,glow=off","--effect","ripple=default"}) == 0);
    REQUIRE(motion.style == "comet_swoop");
    REQUIRE(motion.timing == "fitts");
    REQUIRE(motion.has_turn_radius);
    REQUIRE(motion.effects == std::vector<std::pair<std::string, std::string>>{{"trail","on"},{"glow","off"},{"ripple","default"}});

    REQUIRE(run({"background","cua","launch","--aumid","Microsoft.WindowsNotepad_8wekyb3d8bbwe!App"}) == 0);
    REQUIRE(launch.aumid == "Microsoft.WindowsNotepad_8wekyb3d8bbwe!App");
    REQUIRE(run({"background","cua","windows","--app","Notepad"}) == 0);
    REQUIRE(windows.app == "Notepad");

    // Rejected before the bridge: an index without its snapshot, an unparsable effect, a delivery mode given twice,
    // and the session state verb whose tool Driver 0.48 removed.
    const auto before = calls.size();
    REQUIRE(run({"background","cua","click","--pid","1","--element-index","3"}) != 0);
    REQUIRE(run({"background","cua","key","--pid","1","--key","a","--element-index","3"}) != 0);
    REQUIRE(run({"background","cua","feedback","motion","--effect","trail"}) != 0);
    REQUIRE(run({"background","cua","click","--pid","1","--x","1","--y","2","--delivery-mode","foreground","--provider-json",R"({"delivery_mode":"background"})"}) != 0);
    REQUIRE(calls.size() == before);
    const auto control_count = controls.size();
    REQUIRE(run({"background","cua","session","state"}) != 0);
    REQUIRE(controls.size() == control_count);
}

TEST_CASE("version flag keeps the semantic version first and adds build provenance") {
    const TempConfigDirectory temp;
    const auto text = run_cli({"--version"}, temp.file("config.json"));
    REQUIRE(text.code == 0);
    REQUIRE(text.out.rfind(std::string{KISEKI_TEST_VERSION} + " (commit ", 0) == 0);

    for (const auto& arguments : {std::vector<std::string>{"--version", "--json"}, std::vector<std::string>{"--json", "--version"}}) {
        const auto result = run_cli(arguments, temp.file("config.json"));
        REQUIRE(result.code == 0);
        const auto json = nlohmann::json::parse(result.out);
        REQUIRE(json.at("version") == KISEKI_TEST_VERSION);
        REQUIRE_FALSE(json.at("commit").get<std::string>().empty());
        REQUIRE(json.at("text").get<std::string>() + "\n" == text.out);
    }
}

TEST_CASE("modes json reports static availability for the current platform") {
    const TempConfigDirectory temp;
    const auto result = run_cli({"modes", "--json"}, temp.file("config.json"));
    REQUIRE(result.code == 0);
    const auto json = nlohmann::json::parse(result.out);
    const auto platform = json.at("currentPlatform").get<std::string>();
    REQUIRE((platform == "windows" || platform == "macos" || platform == "linux"));
    for (const auto& mode : json.at("modeMatrix")) {
        const auto platforms = mode.at("platforms");
        const bool listed = std::find(platforms.begin(), platforms.end(), platform) != platforms.end();
        REQUIRE(mode.at("availableOnCurrentPlatform").get<bool>() == listed);
        if (mode.at("id") == "linux-isolated-display") {
            REQUIRE(listed == (platform == "linux"));
        }
    }
    const auto text = run_cli({"modes"}, temp.file("config.json"));
    REQUIRE(text.out.find("Platform support on " + platform) != std::string::npos);
}

TEST_CASE("background desktop status and screenshot route display, state directory, and json") {
    const TempConfigDirectory temp;
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    int calls = 0;
    dependencies.background_desktop_status = [&](const kiseki::cli::BackgroundDesktopStatusOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":42");
        REQUIRE(options.state_directory == temp.file("state"));
        REQUIRE(options.json);
        ++calls;
        return 0;
    };
    dependencies.background_desktop_screenshot = [&](const kiseki::cli::BackgroundDesktopScreenshotOptions& options, kiseki::cli::Io) {
        REQUIRE(options.display == ":42");
        REQUIRE(options.output_path == temp.file("shot.png"));
        REQUIRE(options.json);
        ++calls;
        return 0;
    };
    REQUIRE(kiseki::cli::run({"background", "desktop", "status", "--display", ":42", "--state-dir", temp.file("state").string(), "--json"},
                             temp.file("config.json"), {out, err}, dependencies) == 0);
    REQUIRE(kiseki::cli::run({"background", "desktop", "screenshot", "--display", ":42", "--output", temp.file("shot.png").string(), "--json"},
                             temp.file("config.json"), {out, err}, dependencies) == 0);
    REQUIRE(calls == 2);
}

TEST_CASE("background desktop status and screenshot never fall back to another display") {
    const TempConfigDirectory temp;
    const auto state = temp.file("state");
    const auto status = run_cli({"background", "desktop", "status", "--display", ":987", "--state-dir", state.string(), "--json"},
                                temp.file("config.json"));
    REQUIRE(status.code == 2);
    const auto json = nlohmann::json::parse(status.out);
    REQUIRE(json.at("running") == false);
    const auto state_name = json.at("state").get<std::string>();
    REQUIRE((state_name == "unsupported" || state_name == "not-running"));

    const auto output = temp.file("background.png");
    const auto shot = run_cli({"background", "desktop", "screenshot", "--display", ":987", "--output", output.string()},
                              temp.file("config.json"));
    REQUIRE(shot.code == 2);
    REQUIRE_FALSE(std::filesystem::exists(output));
    if (state_name == "not-running") {
        // The failing display is named; no current-session or portal capture is attempted.
        REQUIRE(shot.err.find(":987") != std::string::npos);
        REQUIRE(shot.err.find("not reachable") != std::string::npos);
        REQUIRE(shot.err.find("portal") == std::string::npos);
    }
}

#ifdef __linux__
TEST_CASE("background desktop treats a pid file naming a non-Xvfb process as stale") {
    const TempConfigDirectory temp;
    const auto state = temp.file("state");
    const auto probe = run_cli({"background", "desktop", "status", "--display", ":987", "--state-dir", state.string(), "--json"},
                               temp.file("config.json"));
    if (nlohmann::json::parse(probe.out).at("state") == "unsupported") {
        SKIP("background desktop support was not compiled in");
    }
    std::filesystem::create_directories(state);
    // This test process is alive but is not Xvfb; stop must not signal it.
    write_text(state / "xvfb_987.pid", std::to_string(static_cast<long long>(::getpid())) + "\n");

    const auto status = run_cli({"background", "desktop", "status", "--display", ":987", "--state-dir", state.string(), "--json"},
                                temp.file("config.json"));
    REQUIRE(status.code == 2);
    const auto json = nlohmann::json::parse(status.out);
    REQUIRE(json.at("state") == "stale-pid-file");
    REQUIRE(json.at("processAlive") == true);

    const auto stop = run_cli({"background", "desktop", "stop", "--display", ":987", "--state-dir", state.string()},
                              temp.file("config.json"));
    REQUIRE(stop.code == 0);
    REQUIRE(stop.out.find("removed stale pid file") != std::string::npos);
    REQUIRE_FALSE(std::filesystem::exists(state / "xvfb_987.pid"));
}
#endif

TEST_CASE("macOS permission checks are machine-readable and fail when not granted") {
    const TempConfigDirectory temp;
    std::ostringstream out, err;
    kiseki::cli::Dependencies dependencies;
    bool called = false;
    dependencies.macos_accessibility_permission = [&](const kiseki::cli::MacPermissionOptions& options, kiseki::cli::Io) {
        REQUIRE(options.json);
        REQUIRE_FALSE(options.prompt);
        called = true;
        return 2;
    };
    REQUIRE(kiseki::cli::run({"permissions", "macos", "accessibility", "--json"}, temp.file("config.json"), {out, err}, dependencies) == 2);
    REQUIRE(called);

    const auto result = run_cli({"permissions", "macos", "screen-recording", "--json"}, temp.file("config.json"));
    const auto json = nlohmann::json::parse(result.out);
    REQUIRE(json.at("permission") == "screen-recording");
    REQUIRE(result.code == (json.at("supported").get<bool>() && json.at("granted").get<bool>() ? 0 : 2));
#ifndef __APPLE__
    REQUIRE(json.at("supported") == false);
    REQUIRE(result.code == 2);
#endif
}
