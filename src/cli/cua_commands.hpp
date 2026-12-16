#pragma once

// CLI aliases are discoverability aids, never an allow-list. The installed
// Driver's dump-docs is authoritative, including optional and new tools.
namespace kiseki::cli::cua {

inline constexpr char reference_version[] = "0.76.4";

struct Tool {
    const char* group;
    const char* verb;
    const char* name;
    bool named = true;
};

inline constexpr Tool shortcuts[] = {
    {"app", "list", "list_apps"}, {"app", "launch", "launch_app"}, {"app", "kill", "kill_app"},
    {"window", "list", "list_windows"}, {"window", "state", "get_window_state"},
    {"window", "front", "bring_to_front"}, {"window", "frame", "set_window_frame"},
    {"window", "debug", "debug_window_info"}, {"window", "tree", "get_accessibility_tree"},
    {"window", "menu", "invoke_menu"}, {"window", "value", "set_value"},
    {"desktop", "state", "get_desktop_state"}, {"desktop", "size", "get_screen_size"},
    {"desktop", "display", "agent_display"},
    {"pointer", "position", "get_cursor_position"}, {"pointer", "move", "move_cursor"},
    {"pointer", "click", "click"}, {"pointer", "double-click", "double_click"},
    {"pointer", "right-click", "right_click"}, {"pointer", "scroll", "scroll"},
    {"pointer", "drag", "drag"}, {"pointer", "down", "mouse_button_down"},
    {"pointer", "up", "mouse_button_up"}, {"pointer", "mouse-drag", "mouse_drag"},
    {"pointer", "parallel-drag", "parallel_mouse_drag"},
    {"keyboard", "type", "type_text"}, {"keyboard", "key", "press_key"},
    {"keyboard", "hotkey", "hotkey"},
    {"clipboard", "read", "clipboard_read"}, {"clipboard", "write", "clipboard_write"},
    {"browser", "state", "get_browser_state"}, {"browser", "prepare", "browser_prepare"},
    {"browser", "navigate", "browser_navigate"}, {"browser", "motion", "browser_motion_policy"},
    {"browser", "click", "browser_click"}, {"browser", "type", "browser_type"},
    {"browser", "dialog", "browser_dialog"}, {"browser", "upload", "browser_set_input_files"},
    {"browser", "download", "browser_download"}, {"browser", "pointer", "browser_pointer"},
    {"browser", "select", "browser_select"},
    {"session", "start", "start_session"}, {"session", "get", "get_session"},
    {"session", "list", "list_sessions", false}, {"session", "end", "end_session"},
    {"overlay", "state", "get_agent_cursor_state"}, {"overlay", "enable", "set_agent_cursor_enabled"},
    {"overlay", "motion", "set_agent_cursor_motion"}, {"overlay", "badge", "set_agent_cursor_badge"},
    {"overlay", "theme", "set_agent_cursor_theme"},
    {"trajectory", "start", "start_recording"}, {"trajectory", "stop", "stop_recording"},
    {"trajectory", "state", "get_recording_state"}, {"trajectory", "replay", "replay_trajectory"},
    {"trajectory", "install-ffmpeg", "install_ffmpeg", false},
    {"memory", "status", "history_status"}, {"memory", "query", "history_query"},
    {"system", "permissions", "check_permissions"}, {"system", "get", "get_config"},
    {"system", "set", "set_config"}, {"system", "check-update", "check_for_update", false},
    {"system", "install-extension", "install_extension", false},
    {"", "zoom", "zoom"}, {"", "verify", "verify_state"}, {"", "batch", "run_steps"},
    {"", "script", "run_script"}, {"", "page", "page"}, {"", "visual-regions", "parse_visual_regions"},
    {"", "theme", "set_agent_cursor_theme"}, {"", "guide", "get_guide", false},
    {"", "health", "health_report", false},
};

// Same argv and streams as the native executable. Aliases disambiguate
// operations for which Kiseki also has its own structured wrapper.
struct Command { const char* verb; const char* name; };
inline constexpr Command native_commands[] = {
    {"mcp","mcp"}, {"mcp-config","mcp-config"}, {"serve","serve"}, {"stop","stop"},
    {"revoke","revoke"}, {"sessions","sessions"}, {"driver-status","status"},
    {"list-tools","list-tools"}, {"driver-describe","describe"}, {"driver-call","call"},
    {"dump-docs","dump-docs"}, {"manifest","manifest"}, {"config","config"},
    {"telemetry","telemetry"}, {"recording","recording"}, {"history","history"},
    {"driver-update","update"}, {"check-update","check-update"}, {"channel","channel"},
    {"doctor","doctor"}, {"diagnose","diagnose"}, {"permissions","permissions"},
    {"autostart","autostart"}, {"kwin-capture","kwin-capture"}, {"skills","skills"},
    {"extension","extension"}, {"perception","perception"}, {"cursor-theme","cursor-theme"},
    {"cursor","cursor"}, {"connect","connect"}, {"test","test"},
};

// Public families of libs/cua/crates/cua-cli. Aliases and future commands
// remain available through "kiseki cua cli -- ...".
inline constexpr const char* cli_families[] = {
    "auth", "connect", "agents", "share", "agent", "sandbox", "config", "viewer", "do", "do-host-consent",
    "mcp", "join", "thread", "skills", "trajectory", "build", "network", "hotspot", "mesh", "experiments",
    "image", "images", "spacesd", "daemon", "runtime", "compat", "cache", "doctor", "run", "jobs",
    "computers", "host", "spaces", "cloud", "devices", "team", "ci", "usage", "connections", "teleport",
    "keyvault", "volume", "telemetry", "bench",
};
}
