#pragma once

#include <filesystem>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "platform/result.hpp"

namespace kiseki::platform::session {

struct CuaCompanion {
    const char* route;
    const char* executable;
    const char* override_name;
    const char* description;
};

// Companion commands never trigger Driver setup, install packages or try a
// different provider when a requested executable is missing.
inline constexpr CuaCompanion cua_companions[] = {
    {"cli", "cua", "KISEKI_CUA_CLI", "Cua SDK CLI, including any new subcommand"},
    {"spaces-cli", "cua-spaces-cli", "KISEKI_CUA_SPACES_CLI", "Spaces build of the Cua CLI"},
    {"spaces-daemon", "cua-spacesd", "KISEKI_CUA_SPACESD", "Guest-side Spaces daemon"},
    {"lume", "lume", "KISEKI_CUA_LUME", "Lume virtual machines on macOS"},
    {"bench-tasks", "cua-bench", "KISEKI_CUA_BENCH", "Cua Bench tasks and evaluation"},
    {"s1-mcp", "cua-s1-mcp", "KISEKI_CUA_S1_MCP", "Configured Cua-S1 decision model MCP server"},
    {"cuabot", "cuabot", "KISEKI_CUA_CUABOT", "Cuabot launcher"},
};

std::filesystem::path cua_companion_path(const CuaCompanion& program);
OperationResult cua_providers();
OperationResult cua_companion_stdio(const std::string& route, std::vector<std::string> args);

std::filesystem::path cua_driver_path();
OperationResult cua_call(const std::string& tool, const nlohmann::json& arguments,
    const std::filesystem::path& output = {});
OperationResult cua_session_call(const std::string& tool, nlohmann::json arguments,
    const std::filesystem::path& output = {});
OperationResult cua_driver_command(const std::vector<std::string>& arguments);
OperationResult cua_driver_stdio(std::vector<std::string> arguments);
// Workflow boundary: install if missing, apply an available update when the automatic check is due (at most once per
// 24 hours per installed version), then make sure the daemon runs. With ENSURE_DAEMON false the daemon is only
// checked when the binary was installed or replaced; callers start it on demand when a tool call finds none.
OperationResult cua_setup(bool update = true, int startup_wait_ms = 30000, bool ensure_daemon = true);
// Explicit check of the selected channel, bypassing the Driver's cache; APPLY installs an available update.
OperationResult cua_update(bool apply, bool force_check = true);

}
