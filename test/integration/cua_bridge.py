"""Offline Cua Driver bridge tests with an optional read-only installed catalog check."""
import argparse
import json
import re
import os
from pathlib import Path
import subprocess
import tempfile
import threading

# trycua/cua cua-driver-rs-v0.76.4, HELP_SUBCOMMANDS and dump-docs.
COMMANDS = """mcp list-tools describe call serve stop revoke status config telemetry
recording update check-update doctor diagnose permissions autostart skills manifest
kwin-capture extension perception channel cursor-theme cursor sessions history connect
mcp-config test dump-docs""".split()
# Public commands in libs/cua/crates/cua-cli. The general SDK CLI has
# a distinct executable and lifecycle from cua-driver.
SDK = """auth connect agents share agent sandbox config viewer do do-host-consent mcp
join thread skills trajectory build network hotspot mesh experiments image images
spacesd daemon runtime compat cache doctor run jobs computers host spaces cloud
devices team ci usage connections teleport keyvault volume telemetry bench""".split()
COMPANIONS = {"cli": "CLI", "spaces-cli": "SPACES_CLI", "spaces-daemon": "SPACESD", "lume": "LUME",
              "bench-tasks": "BENCH", "s1-mcp": "S1_MCP", "cuabot": "CUABOT"}
# contract/manifest.json and additional runtime/platform tool shortcuts.
PORTABLE = """click clipboard_read clipboard_write drag end_session get_agent_cursor_state
get_cursor_position get_desktop_state get_screen_size get_session get_window_state hotkey
invoke_menu list_apps list_sessions list_windows move_cursor parse_visual_regions press_key
scroll set_agent_cursor_badge set_agent_cursor_enabled set_agent_cursor_motion set_agent_cursor_theme
set_window_frame start_session type_text verify_state""".split()
EXTRA = """agent_display bring_to_front browser_click browser_dialog browser_download
browser_motion_policy browser_navigate browser_pointer browser_prepare browser_select
browser_set_input_files browser_type check_for_update check_permissions debug_window_info
double_click get_accessibility_tree get_browser_state get_config get_guide get_recording_state
health_report history_query history_status install_extension install_ffmpeg kill_app launch_app
mouse_button_down mouse_button_up mouse_drag page parallel_mouse_drag replay_trajectory
right_click run_script run_steps set_config set_value start_recording stop_recording zoom""".split()


def check(binary, stub, root):
    if stub.stem != "kiseki_cua_stub" or not stub.is_file():
        raise ValueError("offline tests require the built kiseki_cua_stub executable")
    env = dict(os.environ, KISEKI_CUA_TEST_DIR=str(root), KISEKI_CUA_DRIVER=str(stub),
               KISEKI_CUA_STATE_DIR=str(root / "state"), KISEKI_CUA_SESSION="sample",
               KISEKI_CUA_SOCKET="", KISEKI_CUA_AUTO_UPDATE="0")
    for suffix in COMPANIONS.values():
        env["KISEKI_CUA_" + suffix] = str(stub)
    prefix = [str(binary), "background", "cua"]
    sdk = [str(binary), "cua"]
    args = dict(cwd=root, env=env, text=True, encoding="utf-8", stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    tools = PORTABLE + EXTRA + ["example.future"]
    docs = {"mcp": {"version": "0.76.4", "tools": [
        {"name": t, "input_schema": {"type": "object"}, "read_only": False, "destructive": True,
         "idempotent": False, "description": "fixture"} for t in tools
    ]}, "cli": {"commands": [{"name": c} for c in COMMANDS + ["future-cli"]]}}

    def configure(**settings):
        (root / "config.json").write_text(json.dumps(dict(docs=docs, **settings)), encoding="utf-8")

    def run(*tail, data="", status=0, command_prefix=prefix):
        p = subprocess.run(command_prefix + list(tail), input=data, timeout=15, **args)
        if p.returncode != status:
            raise AssertionError((tail, p.returncode, p.stdout[:300], p.stderr[:600]))
        return p

    def last():
        return json.loads((root / "calls.jsonl").read_text(encoding="utf-8").splitlines()[-1])

    configure()
    catalog = json.loads(run("catalog").stdout)
    bridge = catalog.pop("kiseki")
    assert catalog == docs and bridge["reference_version"] == "0.76.4"
    assert set(bridge["tool_routes"]) == set(tools)
    assert set(bridge["cli_routes"]) == set(COMMANDS + ["future-cli"])
    assert json.loads(run("tools", "--json").stdout) == docs["mcp"]
    assert json.loads(run("describe", "example.future", "--json").stdout) == docs["mcp"]["tools"][-1]
    run("describe", "missing", "--json", status=64)
    for tool in tools:
        route = bridge["tool_routes"][tool].split()
        assert (route[0] == "tool") == (tool == "example.future"), (route, tool)
        payload = {"session": "keep", "opaque": [1, 2, "特殊字元 %PATH% $HOME"]}
        if tool == "run_steps":
            payload["steps"] = [{"tool": "drag", "args": {}}]
        run(*route, "--file", "-", data=json.dumps(payload))
        sent = last()
        assert sent["args"][:2] == ["call", tool], (route, tool, sent)
        assert json.loads(sent["stdin"]) == payload
    run("theme", "--json", "{}")
    assert last()["args"][1] == "set_agent_cursor_theme"
    # CLI transport commands only need argument forwarding. Never execute
    # a real updater, service, permission change or desktop tool.
    configure(argv_only=True)
    for command, route in bridge["cli_routes"].items():
        assert route.startswith("driver -- ") == (command == "future-cli")
        if command == "mcp":
            continue
        flags = ["--version", "--help", "two words", "%PATH%", "back\\slash", "--", "--json"]
        run(*route.split(), *([] if command == "future-cli" else ["--"]), *flags)
        assert last()["args"] == [command] + flags, (route, last()["args"])

    before = (root / "calls.jsonl").stat().st_size
    inventory = json.loads(run("providers", command_prefix=sdk).stdout)
    assert set(inventory) == set(COMPANIONS) | {"driver"}
    assert all(v["found"] for v in inventory.values())
    assert (root / "calls.jsonl").stat().st_size == before
    for route in COMPANIONS:
        run(route, "--", "sample", "--help", "two words", command_prefix=sdk)
        assert last()["args"] == ["sample", "--help", "two words"]
    for family in SDK:
        if family == "mcp":
            continue
        run(family, "--", "example", "--json", command_prefix=sdk)
        assert last()["args"] == [family, "example", "--json"]
    env["KISEKI_CUA_CLI"] = str(root / "missing-provider")
    before = (root / "calls.jsonl").stat().st_size
    run("sandbox", "--", "list", command_prefix=sdk, status=2)
    assert (root / "calls.jsonl").stat().st_size == before
    env["KISEKI_CUA_CLI"] = str(stub)
    configure()
    assert json.loads(run("catalog", command_prefix=sdk).stdout) == docs
    request = {"value": "中文", "extra": {"status": True}}
    run("call", "example.future", "--file", "-", data=json.dumps(request))
    assert json.loads(last()["stdin"]) == request
    run("tool", "example.future", "--file", "-", data=json.dumps(request))
    assert json.loads(last()["stdin"]) == dict(request, session="sample")
    run("browser", "state", "--session", "new", "--json", "{}")
    assert json.loads(last()["stdin"]) == {"session": "new"}
    before = (root / "calls.jsonl").stat().st_size
    run("tool", "click", "--session", "new", "--json", '{"session":"old"}', status=2)
    run("call", "click", "--file", "-", data="[]", status=2)
    assert (root / "calls.jsonl").stat().st_size == before
    configure(exit_code=7, stderr="only stderr")
    result = run("driver", "--", "example", status=7)
    assert result.stderr == "only stderr" and json.loads(result.stdout) == {"args": ["example"]}

    # Keep stdin open for two exchanges. A capture-then-replay proxy hangs here.
    configure()
    for route in (prefix + ["mcp"], prefix + ["driver", "--", "mcp"], sdk + ["mcp"]):
        with subprocess.Popen(route, stdin=subprocess.PIPE, **args) as child:
            timer = threading.Timer(15, child.kill)
            timer.start()
            try:
                for idx, method in enumerate(("initialize", "tools/list")):
                    message = json.dumps({"jsonrpc": "2.0", "id": idx, "method": method}) + "\n"
                    child.stdin.write(message)
                    child.stdin.flush()
                    assert child.stdout.readline() == message
                child.stdin.close()
                assert child.wait(timeout=10) == 0
                assert not child.stdout.read() and not child.stderr.read()
            finally:
                timer.cancel()
    print(f"Driver bridge passed: {len(PORTABLE)} contract tools, {len(EXTRA)} additional tools, "
          f"{len(COMMANDS)} CLI commands, dynamic routes and two live stdio paths")
    print(f"Cua CLI passed: {len(SDK)} families, {len(COMPANIONS)} program routes, SDK MCP stdio and discovery")


def check_source(repo):
    """Check the reference lists directly from a local upstream checkout."""
    root = repo / "libs/cua-driver"
    crates = root / "rust/crates"
    cli = (crates / "cua-driver/src/cli.rs").read_text(encoding="utf-8")
    core = (crates / "cua-driver-core/src/tool.rs").read_text(encoding="utf-8")
    cargo = (root / "rust/Cargo.toml").read_text(encoding="utf-8")
    version = re.search(r'^version\s*=\s*"([^"]+)"', cargo, re.M).group(1)
    manifest = json.loads((root / "contract/manifest.json").read_text(encoding="utf-8"))
    names = {entry["name"] for entry in manifest["tools"]}
    assert names == set(PORTABLE), sorted(names ^ set(PORTABLE))

    def strings(source, field):
        start = source.index("const " + field + ":")
        block = source[start:source.index("];", start)]
        return set(re.findall(r'"([a-z0-9_-]+)"', block))

    commands = strings(cli, "HELP_SUBCOMMANDS") | {"dump-docs"}
    assert commands == set(COMMANDS), sorted(commands ^ set(COMMANDS))
    # The Rust test vocabulary also has a test-only probe and a deprecated alias.
    extras = strings(core, "TOOLS_REQUIRING_CAPABILITIES") - {"probe", "type_text_chars"}
    missing = extras - set(PORTABLE + EXTRA)
    assert not missing, sorted(missing)
    sdk_source = (repo / "libs/cua/crates/cua-cli/src/lib.rs").read_text(encoding="utf-8")
    command_enum = sdk_source.split("enum Command {", 1)[1].split("\n}", 1)[0]
    variants = re.findall(r"^    ([A-Z][A-Za-z]+)\b", command_enum, re.M)
    hidden = {"WifToken", "Fleet", "Pools", "Machines", "DumpDocs"}
    families = {re.sub(r"(?<!^)(?=[A-Z])", "-", v).lower() for v in variants if v not in hidden}
    assert families == set(SDK), sorted(families ^ set(SDK))
    print(f"Cua SDK CLI: all {len(families)} public command families match")
    print(f"Driver {version}: {len(names)} contract tools and {len(commands)} CLI commands match, "
          f"{len(extras)} production names in the capability test list covered")


def check_installed(binary):
    """Read docs only. Do not run setup, send actions or modify a real installation."""
    proc = subprocess.run([str(binary), "background", "cua", "catalog"], check=True,
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, timeout=30)
    doc = json.loads(proc.stdout)
    tools = {entry["name"] for entry in doc["mcp"]["tools"]}
    commands = {entry["name"] for entry in doc["cli"]["commands"]}
    assert tools and tools == set(doc["kiseki"]["tool_routes"])
    assert commands and commands == set(doc["kiseki"]["cli_routes"])
    print(json.dumps({"driver": doc["mcp"]["version"], "reference": doc["kiseki"]["reference_version"],
                      "tools": len(tools), "commands": len(commands),
                      "generic_tools": sorted(tools - set(PORTABLE + EXTRA)),
                      "generic_commands": sorted(commands - set(COMMANDS))}, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path, nargs="?")
    parser.add_argument("stub", type=Path, nargs="?")
    parser.add_argument("--upstream", type=Path, help="path to a local trycua/cua source tree")
    parser.add_argument("--installed", type=Path, help="path to kiseki, for read-only Driver discovery")
    opts = parser.parse_args()
    if opts.upstream:
        check_source(opts.upstream)
    if opts.installed:
        check_installed(opts.installed.resolve())
    if opts.binary and opts.stub:
        with tempfile.TemporaryDirectory(prefix="kiseki bridge ") as directory:
            check(opts.binary.resolve(), opts.stub.resolve(), Path(directory))
    elif opts.binary or opts.stub or not (opts.upstream or opts.installed):
        parser.error("provide both the kiseki and stub executables, --upstream or --installed")
