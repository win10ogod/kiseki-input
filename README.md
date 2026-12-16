# Kiseki Input

[English](README.md) | [繁體中文](README.zh-TW.md) | [简体中文](README.zh-CN.md) | [Security Policy](SECURITY.md) | [Install Guide](docs/install.md) | [CUA Guide](docs/cua.md) | [Roadmap](docs/roadmap.md)

**A fast, local-first native C++ desktop automation CLI built for AI agents and developers.**

Kiseki Input brings precision keyboard & mouse input, optional Windows driver-level input (`IbInputSimulator`), high-speed screenshots & 60 FPS burst capture, structured UI tree observation, replayable JSON macros, Agivar-style teaching recordings, isolated Linux `Xvfb` background desktops, and optional [Cua Driver](https://github.com/trycua/cua) integration into one compact executable — with **strict local security boundaries** and zero cloud telemetry.

---

## Why Kiseki Input?

- **One small native C++ binary across Windows, macOS, and Linux** — no bloated Electron runtime, no brittle Python GUI dependency stack for core automation.
- **Explicit, agent-safe operation modes (`kiseki modes --json`)** — separates foreground input/capture, non-activating selected-window capture, isolated Linux `Xvfb` desktops, non-visual UI observation (`Windows UIA` / `macOS AX`), and optional Cua Driver routing so agents never confuse background actions with desktop screenshots.
- **Windows driver-level input, hardened by default** — ships optional `IbInputSimulator.dll` support loaded strictly from the executable directory (resistant to DLL search-order hijacking), with automatic transparent fallback to Windows `SendInput`.
- **Teach AI agents without uploading gigabytes of video** — `kiseki teach record` captures native OS input hooks + anchored keyframes into a compact, inspectable bundle (`actions.json`, `timeline.json`, `keyframes/`, `SKILL.md`) that compiles directly into reusable agent skills.
- **Security & trust by design** — the embedded WebUI is **configuration-only**, bound to loopback by default, and protected with per-launch CSPRNG CSRF tokens, `Host`/`Origin`/`Sec-Fetch-Site` validation, and strict CSP headers. Read [SECURITY.md](SECURITY.md) for the full threat model.
- **Honest platform diagnostics** — `kiseki capabilities` and `kiseki doctor` report real backend, driver, and OS permission status instead of silently faking support.

---

## See It Work

All GIFs below were captured from live CLI runs: Windows demos run macros on the visible desktop, Linux runs inside an isolated `Xvfb` `DISPLAY`, and macOS uses the optional Cua Driver provider (`kiseki background cua`) while Safari remained frontmost and the physical cursor did not move.

| Macro input in Notepad | Mouse macro in Paint | Heartbeat notification |
| --- | --- | --- |
| ![Kiseki CLI typing text into Notepad](docs/assets/demos/notepad-unicode.gif) | ![Kiseki CLI drawing a heart in Paint](docs/assets/demos/paint-macro.gif) | ![Kiseki heartbeat notification](docs/assets/demos/heartbeat-notification.gif) |

| Linux isolated `Xvfb` DISPLAY | macOS CUA background |
| --- | --- |
| ![Kiseki Linux isolated Xvfb background desktop demo](docs/assets/demos/linux-isolated-display.gif) | ![Kiseki macOS CUA background TextEdit demo](docs/assets/demos/macos-cua-background.gif) |

---

## Security & Trust at a Glance

Desktop automation tools deserve scrutiny. Kiseki Input is engineered so you can inspect and trust every boundary before running it:

| Surface | Protection |
| --- | --- |
| **Embedded WebUI (`kiseki config-ui`)** | Configuration-only (`GET/PUT /api/config`, `GET /api/capabilities`). Zero execution, input, screenshot, or shell routes. Loopback-only by default (`--allow-non-loopback` required for LAN binding), per-launch 256-bit CSRF token, `Host`/`Origin`/`Sec-Fetch-Site` validation, strict CSP, and no `innerHTML` sinks. |
| **Windows Driver DLL (`IbInputSimulator.dll`)** | Loaded exclusively from `kiseki.exe`'s own directory (`LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR \| LOAD_LIBRARY_SEARCH_SYSTEM32`) with `SetDefaultDllDirectories`. Never used as a security or anti-cheat bypass. |
| **Linux Isolated Desktops (`Xvfb`)** | Authenticated with a per-session 128-bit `MIT-MAGIC-COOKIE-1` Xauthority file (`0600`), per-UID `0700` state locking, and verified PID/start-time teardown. |
| **Privacy & Local Storage** | Zero telemetry or cloud uploads. Atomic `0600` config/state writes with symlink refusal. Bundled skill scripts fence untrusted recording text against prompt injection and never auto-execute untrusted `build/` binaries from CWD. |
| **Optional Cua Driver Runtime** | Automatic setup enforces HTTPS-only + TLS 1.2+, stages scripts into private temp directories (no `curl \| bash`), uses direct process creation (no shell interpolation), and supports full opt-out (`KISEKI_CUA_AUTO_UPDATE=0`, `KISEKI_CUA_DRIVER`, `CUA_DRIVER_RS_VERSION`). |
| **Verified Releases** | Built in GitHub Actions across all 5 targets with `.sha256` checksum sidecars verified before release publication. |

See [SECURITY.md](SECURITY.md) for the complete security architecture, verification commands, and vulnerability reporting process.

---

## Install

Download the installer or portable archive for your platform from [GitHub Releases](https://github.com/win10ogod/kiseki-input/releases):

| Platform | Recommended Package | Portable Archive |
| --- | --- | --- |
| Windows 10/11 x64 | `KisekiInput-*-Windows-AMD64.exe` | `.zip` |
| macOS 14+ (Apple Silicon) | `KisekiInput-*-Darwin-arm64.pkg` | `.tar.gz` |
| macOS 14+ (Intel) | `KisekiInput-*-Darwin-x86_64.pkg` | `.tar.gz` |
| Linux x64 (Ubuntu 22.04+ / Debian) | `KisekiInput-*-Linux-x86_64.deb` | `.tar.gz` |
| Linux arm64 (Ubuntu 22.04+ / Debian) | `KisekiInput-*-Linux-aarch64.deb` | `.tar.gz` |

Every package ships with a matching `.sha256` checksum file. Verify the checksum before running an installer (see [SECURITY.md](SECURITY.md#6-release-integrity--verification) and the [step-by-step installation guide](docs/install.md); an offline guide is bundled at `share/kiseki/install.html`).

### Try It in 60 Seconds

```bash
# 1. Inspect capabilities, drivers, and operation modes (read-only)
kiseki --version
kiseki doctor
kiseki modes --json
kiseki capabilities

# 2. Discover windows and observe structured UI without screenshots
kiseki target list
kiseki observe ui --target-title "Notepad" --provider auto

# 3. Capture desktop or 60 FPS burst screenshots
kiseki screenshot desktop --output screenshot.bmp
kiseki screenshot burst --directory frames --prefix frame --frames 8 --fps 60

# 4. Validate and run a replayable JSON macro
kiseki macro validate --file docs/assets/demos/demo-notepad-unicode.json

# 5. Record a compact teaching bundle for AI agents (toggle start / stop)
kiseki teach record --output artifacts/teach/save-flow --frame-interval-ms 500 --text "Open settings and save"
kiseki teach record

# 6. Open the loopback-only configuration & teaching-bundle viewer WebUI
kiseki config-ui
```

> If `kiseki` is not on `PATH` after building from source, invoke the built binary directly (for example `build/Debug/kiseki.exe` on Windows multi-config builds).

---

## Platform & Capability Matrix

| Capability | Windows (x64) | Linux (X11 / Xvfb / Wayland) | macOS 14+ (arm64 / x64) |
| --- | --- | --- | --- |
| **Global Input** | `SendInput` + optional `IbInputSimulator.dll` driver backend | Native X11 / XTest (Wayland global input not exposed natively) | Quartz `CGEvent` (requires Accessibility grant) |
| **Screenshots & Burst** | D3D11 Desktop Duplication / GDI / `PrintWindow` | X11 `XGetImage`; Wayland desktop capture via XDG Desktop Portal | ScreenCaptureKit (requires Screen Recording grant) |
| **Structured UI Observation** | Windows UI Automation (`--provider uia`) + window tree | Window tree (`--provider window-tree`) | macOS Accessibility/AX (`--provider ax`) + window tree |
| **Native Background Operation** | Non-activating `background window screenshot`; Win32 message helpers for accepting windows | Authenticated isolated `Xvfb` desktop (`background desktop ...`) + X11 window helpers | Active-session native APIs + optional CUA provider |
| **Optional Cua Driver (`background cua`)** | Native Windows `cua-driver` in interactive desktop session | Native Linux `cua-driver` in graphical session | Native macOS `CuaDriver.app` (Accessibility + Screen Recording) |
| **Teaching Recorder** | Native Win32 hooks + keyframes | X11 RECORD extension + keyframes | Quartz Event Taps + keyframes |

### Important Boundaries

- **Operational actions are CLI-only.** The WebUI edits configuration and inspects local teaching bundles via the browser File API; it cannot trigger input, capture, notifications, daemon actions, or process launches.
- **Game-class programs:** Game-class programs support targeted high-speed screenshot where available; background keyboard/mouse only works for targets that accept system window messages or public automation interfaces.
- **Driver input is not a bypass.** Optional `IbInputSimulator.dll` support on Windows follows the limits of the installed driver, OS session, UIPI boundary, and target application. See [docs/roadmap.md](docs/roadmap.md) for the Windows driver-level input architecture and ecosystem comparison (including Microsoft VHF / UMDF2 and signed `uiAccess`).
- **Screenshot formats & coordinates:** Screenshots are system-level captures written as PNG or BMP according to the output extension (D3D11/GDI/`PrintWindow` on Windows, X11 `XGetImage` or XDG Desktop Portal on Linux, ScreenCaptureKit on macOS). See [screenshot files and coordinates](docs/native-input.md#screenshot-files-and-coordinates).

---

## Operation Modes

Run `kiseki modes` (human-readable) or `kiseki modes --json` (machine-readable) so agents always pick matching action and verification commands:

| Goal | Command Family | Background? | Verify With |
| --- | --- | --- | --- |
| Current-session typing, clicking, dragging | `kiseki input ...` | No | `kiseki screenshot desktop` or `kiseki screenshot window` |
| Current-session screenshot or 60 FPS burst | `kiseki screenshot desktop\|burst\|window\|window-burst ...` | No | Same command family |
| Non-activating selected-window capture | `kiseki background window screenshot ...` | Yes | Same command |
| Selected-window message/API helper | `kiseki background window text\|key\|mouse\|drag ...` | Yes (target-dependent) | `kiseki background window screenshot` |
| Linux isolated virtual display | `kiseki background desktop ...` | Yes | `kiseki background desktop screenshot` |
| Cua Driver target-routed app automation | `kiseki background cua ...` | Yes (provider-dependent) | `kiseki background cua screenshot` or `background cua state --output` |
| Non-visual UI structure | `kiseki observe ui ...` | Observation only | Structured JSON output |

Core agent rules:
1. Verify background actions only with a screenshot or observation from the **same background family** (never verify background actions with `screenshot desktop`).
2. Prefer `observe ui` before screenshot loops whenever structured UI elements are sufficient.

---

## Command Map

```text
# Configure, inspect, and diagnose
kiseki config path|show|validate
kiseki config-ui [--host 127.0.0.1] [--port 8787] [--allow-non-loopback]
kiseki capabilities
kiseki doctor
kiseki modes [--json]
kiseki permissions macos screen-recording [--prompt] [--open-settings] [--json]
kiseki permissions macos accessibility [--prompt] [--open-settings] [--json]

# Discover targets and inspect UI structure
kiseki target list [--target-title <text>|--target-pid <pid>|--target-window-id <id>]
kiseki target inspect [target selector]
kiseki observe ui [target selector] --provider auto|uia|ax|window-tree

# Current-session capture and input
kiseki screenshot desktop|window|burst|window-burst ...
kiseki input key|combo|text|mouse|drag|sequence ...

# Background and isolated operation
kiseki background window screenshot [target selector] --output window.png
kiseki background window text|key|mouse|drag [target selector] ...
kiseki background desktop start|status|launch|screenshot|text|key|mouse|stop [--state-dir DIR] ...
kiseki background cua setup|status|update|tools|describe|call|driver ...
kiseki background cua launch|windows|state|screenshot|click|text|key|hotkey|drag|draw ...
kiseki background cua feedback status|enable|disable|motion|preset ...
kiseki background cua browser state|prepare|navigate|click|type|dialog|upload|download|pointer|select --json ...
kiseki background cua session start|get|list|end ...
kiseki background cua visual-regions|theme --json ...
kiseki background cua guide|health --json ...
kiseki background cua recording|extension|cursor-theme|cursor|manifest|doctor|skills|history|perception|config -- ...

# Repeatable workflows, teaching bundles, and heartbeat daemon
kiseki macro validate|run --file macro.json
kiseki teach record [--output session-dir] [--duration-ms n] [--text "..."]
kiseki teach annotate --session session-dir --frame-index n|--event-index n --text "..."
kiseki teach transcribe --audio-file note.wav --output transcript.json
kiseki daemon run [--once]
```

---

## Macros & Precise Input Sequences

Macros are declarative JSON files executed strictly by the CLI — ideal for repeatable UI checks and multi-step desktop workflows:

```json
{
  "name": "paint-demo",
  "steps": [
    {"type": "combo", "keys": "win+r", "backend": "system"},
    {"type": "text", "text": "mspaint.exe"},
    {"type": "key", "key": "enter", "backend": "system"},
    {"type": "sleep", "ms": 500},
    {"type": "drag", "file": "artifacts/live-test/heart-points.txt", "backend": "system"},
    {"type": "screenshot", "output": "artifacts/live-test/paint-macro.bmp"},
    {"type": "background-screenshot", "targetTitle": "Paint", "output": "artifacts/live-test/paint-background.bmp"}
  ]
}
```

Supported step types: `key`, `combo`, `text`, `mouse`, `drag`, `background-mouse`, `background-drag`, `screenshot`, `background-screenshot`, and `sleep`. `kiseki input sequence --file` uses the same validated executor and automatically releases held keys/buttons on completion, error, or cancellation. See [docs/native-input.md](docs/native-input.md) for timing details and live examples under `docs/assets/demos/`.

---

## Teaching Recordings & Bundled Agent Skills

Choose a fresh output directory for each recording. A completed recording publishes `manifest.json` last. `teach annotate` follows the manifest's `framesFile`, `eventsFile` and `annotationsFile` paths and checks that each requested ID exists before saving.

`kiseki teach record` creates an Agivar-style teaching bundle optimized for LLM agents — compact native input timelines plus anchored keyframes rather than raw video:

```text
manifest.json          # Metadata, event source, selected keyframes
actions.json           # Compact normalized action sequence (source of truth)
frames.json            # Full captured frame index
timeline.json          # Timestamp-aligned actions and selected keyframes
events.jsonl           # Raw native OS hook/tap/XRecord event stream
instruction.txt        # Optional human goal text
annotations.json       # Frame/action annotations exported from CLI or WebUI
keyframes/             # Anchored BMP keyframes
SKILL.md               # Bundle reading guide
```

Kiseki ships two ready-to-use agent skills under `skills/` (installed to `share/kiseki/skills`):

| Skill | Purpose |
| --- | --- |
| [kiseki-project](skills/kiseki-project/SKILL.md) | Runtime discovery, mode selection, precise input/capture, UI observation, verification, and platform development guides. |
| [kiseki-teach-recording](skills/kiseki-teach-recording/SKILL.md) | Recording, safe stop/status control, strict bundle validation, and drafting reusable agent skills from demonstrations. |

```bash
# Read-only runtime check & Python helper test suite (Python 3.9+, stdlib only)
python3 skills/kiseki-project/scripts/inspect_runtime.py --probe
python3 -m unittest discover -s test/skills -v
```

Optional audio transcription (`kiseki teach transcribe`) uses the bundled `tools/teach_transcribe.py` helper with `faster-whisper` and supports `--revision` pinning and `--no-download` offline mode.

---

## Optional Cua Driver Integration (`trycua/cua`)

When you want target-routed background automation across macOS, Linux, or Windows, Kiseki integrates seamlessly with upstream [trycua/cua](https://github.com/trycua/cua) (`cua-driver`):

```bash
kiseki background cua setup
kiseki background cua status
kiseki background cua windows
kiseki background cua tools
kiseki background cua call get_window_state --file request.json
```

- **Upstream capabilities without waiting for Kiseki:** `tools`, `describe`, `call`, and `driver -- ...` forward to the installed `cua-driver` without shell interpretation, so its current features (`delivery_mode`, `get_user_input_events`, permission modes, cursor themes, browser tools) are available at once. `background cua catalog` lists the installed Driver's CLI, `tools --json` and `describe NAME --json` return its schemas, `call NAME --file -` reads JSON from a pipe, and `driver --stdio -- ...` connects the terminal or pipe to interactive commands.
- **Workflow-boundary updates with full opt-out:** `setup`, `windows`, and `launch` install a missing official `cua-driver` and check for updates at workflow start; mid-workflow actions never restart the daemon. Set `KISEKI_CUA_AUTO_UPDATE=0`, `KISEKI_CUA_DRIVER`, or `CUA_DRIVER_RS_VERSION` to pin or disable automatic updates.

See [docs/cua.md](docs/cua.md) for session workflows, snapshot tokens, Windows/Linux/macOS caveats, and environment variables.

---

## Build From Source

Requires a C++20 compiler and CMake 3.24+ (dependencies `CLI11`, `nlohmann/json`, `cpp-httplib`, and `Catch2` are fetched with pinned SHA-256 verification):

```bash
cmake -S . -B build -DKISEKI_BUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

- On Linux, install `libx11-dev libxtst-dev libglib2.0-dev libgdk-pixbuf-2.0-dev` for full X11 + Wayland Portal screenshot support.
- On Windows, pass `-DKISEKI_IBINPUTSIMULATOR_SOURCE=<path>` and `-DKISEKI_VCPKG_ROOT=<path>` to build and bundle `IbInputSimulator.dll` alongside `kiseki.exe`.

---

## License

Kiseki Input's own source code is released under the [MIT License](LICENSE). The MIT License covers Kiseki Input only: it does not cover the third-party components it is built with or can drive, which keep their own licenses. Build-time dependencies (CLI11, nlohmann/json, cpp-httplib, Catch2) and the optional `IbInputSimulator.dll` are listed in [cmake/PackageNotices.txt](cmake/PackageNotices.txt), and their license files are installed under `share/kiseki/licenses`. Cua Driver is a separate program installed from its own official installer under its own terms; see [cua.ai](https://cua.ai).

## Credits

- Special thanks to [Chaoses-Ib/IbInputSimulator](https://github.com/Chaoses-Ib/IbInputSimulator) — Kiseki Input's optional Windows driver-level input backend is built around `IbInputSimulator.dll`.
- Thank you to [trycua/cua](https://github.com/trycua/cua) for `cua-driver`, providing the optional cross-platform background computer-use backend.
- Thanks to Codex and GPT-5.5 for implementation assistance, live Windows testing, macro verification, and demo production.
