# Operating Recipes (Copy-Paste Reference)

Before running commands below, set:
- `kiseki_exe` = path returned by `inspect_runtime.py --probe`
- `run_dir="artifacts/live-test/<unique-task-id>"` (`mkdir -p "$run_dir"`; never delete an older run to reuse its name)

---

## Recipe 1: Discover Target & Observe State (Read-Only)

```bash
# 1. List windows and pick the exact window ID (prefer ID over ambiguous title substring)
"$kiseki_exe" target list

# 2. Inspect child receiver handles / geometry when needed
"$kiseki_exe" target inspect --target-window-id "$target_id"

# 3. Prefer structured UI tree over screenshots for buttons/inputs/text
"$kiseki_exe" observe ui --target-window-id "$target_id" --provider auto

# 4. Take a screenshot ONLY when you need pixels, canvas, or visual verification
"$kiseki_exe" screenshot window --target-window-id "$target_id" --output "$run_dir/before.png" --json
```

Rules:
- Read `source` and `fallbackReason` from `observe ui`. Never silently replace an explicit `--provider uia` or `--provider ax` request.
- If a control is missing from a truncated tree, increase `--max-depth` / `--max-elements` instead of assuming it does not exist.
- Output extension picks `.png` or `.bmp`. Both preserve captured pixel dimensions.

---

## Recipe 2: Current-Session Input (`input ...`)

Use when foreground control is allowed. `screenshot window` does **not** focus the target — confirm foreground focus before typing.

```bash
# Literal UTF-8 text (always prefer --file if text contains quotes, spaces, or shell characters)
"$kiseki_exe" input text --file "$run_dir/payload.txt"

# Physical key or shortcut
"$kiseki_exe" input key --key enter
"$kiseki_exe" input combo --keys ctrl+s

# Multi-step held keys, chords, wheel, or timed mouse paths (always validate first!)
"$kiseki_exe" macro validate --file "$run_dir/sequence.json"
"$kiseki_exe" input sequence --file "$run_dir/sequence.json"
```

Rules:
- Keep held-key/held-button actions in **one** `input sequence` call so Kiseki automatically releases everything on completion, error, or cancellation.
- A standalone `down` command stays held until you send the matching `up`.
- Paths inside `sequence.json` resolve from the process working directory (run from repo root).
- Full schema (`action`, `holdMs`, `atMs`, `x y time_ms`, wheel units): [native input guide](../../../docs/native-input.md). Do not thin paths or add blanket sleeps to mask failures.

---

## Recipe 3: Selected-Window Background (`background window ...`)

Works only for targets that accept normal Win32/X11 window messages. Always verify with `background window screenshot`.

```bash
"$kiseki_exe" target inspect --target-window-id "$target_id"
"$kiseki_exe" background window screenshot --target-window-id "$target_id" --output "$run_dir/bg-before.png" --json
"$kiseki_exe" background window text --target-window-id "$target_id" --text "hello"
"$kiseki_exe" background window screenshot --target-window-id "$target_id" --output "$run_dir/bg-after.png" --json
```

---

## Recipe 4: Linux Isolated Xvfb Desktop (`background desktop ...`)

Runs apps on a private Xauthority-authenticated `DISPLAY` without touching the user's real desktop.

```bash
"$kiseki_exe" background desktop status --display :99 --json
"$kiseki_exe" background desktop start --display :99
"$kiseki_exe" background desktop launch --display :99 --command "xeyes"
"$kiseki_exe" background desktop screenshot --display :99 --output "$run_dir/xvfb.png"
# Stop only if this task started :99 and the user didn't ask to keep it running:
"$kiseki_exe" background desktop stop --display :99
```

---

## Coordinate Cheat Sheet (Do Not Guess!)

| Mode / Platform | Coordinate Formula | Common Mistake to Avoid |
| --- | --- | --- |
| **Windows `input ...`** | Virtual-screen pixels from `--json` `coordinates` (`origin + pixel`) | Do not use window-local pixels as screen coordinates |
| **Windows `background window ...`** | Client area pixels: subtract `coordinates.clientArea.x / y` from window screenshot pixels | Do not click title-bar pixels as client coordinates |
| **macOS `input ...`** | `screen = origin + pixel / scale` (Retina screenshots are often 2× points) | Do not feed raw Retina pixels without dividing by `scale` |
| **CUA `background cua ...`** | Prefer `element_token`; for `x/y`, use latest screenshot pixels (`ratio = screenshot_width / window_bounds.width`) | Never trust `screenshot_scale` after image downscaling; see [CUA recipe](cua.md) |

---

## Error → Exact Next Action

| Observed problem | Exact next step (Do NOT improvise) |
| --- | --- |
| Window title matches multiple windows or vanished | Run `target list`, pick the exact `--target-window-id` |
| Command exited 0, but app state did not change | Check in order: (1) target/focus, (2) coordinate transform, (3) control enabled/selected, (4) whether app accepts this backend |
| Text typed into the terminal instead of the app | **STOP typing.** Inspect foreground window, focus target app, check whether partial text landed in terminal |
| App is still loading or saving asynchronously | Poll `observe ui` or matching screenshot until ready; keep user timeout constraints |
| macOS permission denied from SSH | Check `permissions macos screen-recording --json` / `accessibility --json`; rerun from authorized GUI Terminal/app |
| Linux screenshot/input fails | Check `DISPLAY`, `WAYLAND_DISPLAY`, `XAUTHORITY`, or portal error; missing SSH `DISPLAY` does not mean no desktop exists |
| `teach record` stop timed out | Use `recording_control.py status/stop`; **NEVER** run `teach record` again |
| Command timed out on text/save/click | **Inspect state first** to see if it already took effect; NEVER blindly repeat non-idempotent actions |
