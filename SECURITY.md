# Security Policy & Architecture

Kiseki Input is a **local-first desktop automation CLI**. Because a desktop automation tool interacts directly with input devices, screen capture, local files, and optional native providers, Kiseki enforces explicit trust boundaries and defense-in-depth defaults across every platform.

## Trust Boundaries & Built-In Protections

### 1. CLI-First Execution, Configuration-Only WebUI

The embedded local WebUI (`kiseki config-ui`) exposes only three HTTP endpoints:

- `GET /api/config`
- `PUT /api/config`
- `GET /api/capabilities`

It **never** exposes endpoints for keyboard/mouse input, screenshots, macro execution, notifications, daemon control, process launch, or shell commands. Teaching bundle review in the WebUI reads files locally in the browser via the File API without uploading them to the server.

WebUI network and browser protections:

- **Loopback-only by default:** Saved configuration only permits loopback `webui.host` values (`127.0.0.1`, `::1`, `localhost`). Binding to a non-loopback interface requires an explicit CLI opt-in (`kiseki config-ui --host <addr> --allow-non-loopback`).
- **DNS rebinding & cross-origin defense:** Every request must carry an allowed `Host` header matching the bound interface/port; browser `Origin` and `Sec-Fetch-Site` headers are validated strictly.
- **Per-launch CSRF protection:** Each WebUI process generates a 256-bit CSPRNG token (`BCryptGenRandom` on Windows, `arc4random_buf` on macOS, `/dev/urandom` on Linux), injects it into `/` as `<meta name="kiseki-token">`, and verifies `X-Kiseki-Token` in constant time on mutating requests.
- **Strict HTTP headers & input bounds:** Responses set `Content-Security-Policy`, `X-Frame-Options: DENY`, `X-Content-Type-Options: nosniff`, `Referrer-Policy: no-referrer`, and `Cache-Control: no-store`. Request bodies are capped at 64 KiB, JSON nesting depth is capped at 32, server 500 responses omit internal filesystem paths, and the frontend avoids `innerHTML` DOM sinks.

### 2. Windows Driver-Level Input (`IbInputSimulator.dll`)

Kiseki supports optional Windows driver-level input through `IbInputSimulator.dll` while guarding against library-loading and privilege misuse:

- **Safe DLL loading:** At startup, the CLI locks down Windows DLL search paths with `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)`. `IbInputSimulator.dll` is loaded exclusively from the directory containing `kiseki.exe` using `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)` — never from the current working directory or `PATH`.
- **Explicit fallback & transparency:** If `IbInputSimulator.dll` is absent or cannot initialize, Kiseki explicitly falls back to Windows `SendInput` and reports driver availability through `kiseki capabilities` and `kiseki doctor`.
- **Non-bypass stance:** Driver-level input is **not** a security, privilege, or anti-cheat bypass. It operates strictly within OS session isolation, Windows UIPI rules, installed driver prerequisites, and target application boundaries.

### 3. Linux Isolated Background Desktops (`Xvfb`)

When running `kiseki background desktop start`, Kiseki isolates the virtual X11 display:

- Generates a per-session 128-bit CSPRNG `MIT-MAGIC-COOKIE-1` Xauthority file (`0600`) passed to `Xvfb -auth <file> -noreset` and exported via `XAUTHORITY` to child processes launched inside that display.
- Stores runtime state inside per-UID `0700` directories with `flock` locking, symlink refusal, and PID + process-start-time + executable verification before signaling an Xvfb process on `stop`.

### 4. Local-First Privacy & Teaching Recordings

- **No telemetry or cloud upload:** Kiseki does not send usage telemetry, screenshots, keystrokes, or configuration to any remote server.
- **Private local state:** Configuration files, recording state, and transcripts are written atomically with symlink rejection and private permissions (`0700` directories, `0600` files on POSIX).
- **Recording hygiene:** `kiseki teach record` records native input events and screen frames while active. Do not type passwords, tokens, recovery keys, or sensitive personal data while a recording is running, and review generated bundles before sharing them.
- **Safe bundled skill helpers:** Python helpers under `skills/` reject path traversal and symlinks escaping a teaching bundle, verify stop files belong strictly to the active bundle directory, fence untrusted recorded titles/instructions/annotations when drafting `SKILL.md` evidence, and refuse to auto-execute untrusted `build/kiseki` binaries from the caller's working directory.

### 5. Optional Cua Driver Integration (`trycua/cua`)

The optional `kiseki background cua ...` commands integrate with the upstream [trycua/cua](https://github.com/trycua/cua) `cua-driver` runtime:

- **Hardened installation & process launch:** Automatic installation enforces HTTPS-only URLs and redirects with TLS 1.2+, stages downloaded installer scripts in private temporary directories before execution (never piping directly into a shell), resolves `powershell.exe` from System32 on Windows, and invokes `cua-driver` directly via OS process creation APIs without shell interpolation.
- **Full user control & opt-out:**
  - Skip automatic updates for one command: `kiseki background cua setup --no-update`
  - Disable automatic updates persistently: `KISEKI_CUA_AUTO_UPDATE=0`
  - Pin an exact audited binary: `KISEKI_CUA_DRIVER=/absolute/path/to/cua-driver`
  - Pin a specific upstream version: `CUA_DRIVER_RS_VERSION=<version>`
  - Connect to a user-managed daemon socket: `KISEKI_CUA_SOCKET=<socket-or-pipe>`

### 6. Release Integrity & Verification

Official releases are built in GitHub Actions across five targets (Windows x64, macOS arm64/x64, Linux x64/arm64). Every package ships with a `.sha256` checksum sidecar verified before release publication, and release jobs refuse to overwrite an already-published non-draft release.

Release installers do not currently carry a commercial EV or Apple Developer ID code-signing certificate. **Always verify the `.sha256` checksum** against the official [GitHub Releases](https://github.com/win10ogod/kiseki-input/releases) page rather than disabling OS protections globally:

```powershell
# Windows (PowerShell)
Get-FileHash .\KisekiInput-0.1.0-Windows-AMD64.exe -Algorithm SHA256
Get-Content .\KisekiInput-0.1.0-Windows-AMD64.exe.sha256
```

```bash
# macOS
shasum -a 256 -c KisekiInput-0.1.0-Darwin-arm64.pkg.sha256

# Linux
sha256sum -c KisekiInput-0.1.0-Linux-x86_64.deb.sha256
```

## Reporting a Vulnerability

If you discover a security vulnerability in Kiseki Input:

1. **Prefer private disclosure:** Report it via GitHub Security Advisories on [win10ogod/kiseki-input](https://github.com/win10ogod/kiseki-input/security) when enabled, or open a minimal issue requesting a private contact channel before posting exploit details publicly.
2. **Include reproduction details:** Target OS/architecture, `kiseki --version`, build or package origin, affected command/component, and minimal reproduction steps.
3. **Redact sensitive local data:** Remove private window titles, usernames, tokens, or screenshots containing confidential material before attaching logs.

Security fixes are prioritized ahead of feature work and accompanied by regression tests covering the affected boundary.
