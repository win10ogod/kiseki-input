---
name: kiseki-project
description: Operate desktop apps with Kiseki Input or develop its CLI and platform backends. Use for target discovery, structured observation, screenshots, precise keyboard/mouse sequences, selected-window or isolated-display operations, configuration, and native verification.
---

# Kiseki Project

Kiseki is a native C++ CLI for desktop automation. **All actions run through CLI commands.** The WebUI is strictly for config editing and local teaching-bundle viewing.

## 5 Hard Rules (Never Break)

1. **NEVER mix operation and verification families:** verify `background ...` actions ONLY with the matching `background ...` screenshot/state command, NEVER with `screenshot desktop`.
2. **NEVER silently switch modes:** if a `background` command fails or is refused, report it or ask before touching foreground `input ...`.
3. **NEVER assume input succeeded without checking:** always verify state after acting (`observe ui`, `state`, or matching screenshot).
4. **NEVER guess IDs or coordinates:** always discover current PID/window IDs first; native IDs and CUA IDs are separate namespaces.
5. **NEVER rerun full setup or ask again for already-authorized work:** keep the task's established executable, target, mode, and timing.

---

## Step 0: Pick Your Task (Read Only the Matching Link)

| What the user wants | Do first | Open only if needed |
| --- | --- | --- |
| Operate or inspect a desktop app | Run Step 1 → Step 2 → Step 3 below | [Operating recipes](references/operating.md) |
| Use CUA background automation | Run Step 1 → open CUA recipe | [CUA recipe](references/cua.md) |
| Draw, drag, or paint on a canvas | Run Step 1 → open Drawing checklist | [Drawing checklist](references/drawing-apps.md) |
| Inspect, stop, or record a teaching bundle | **STOP here** and switch to the teaching skill | [kiseki-teach-recording](../kiseki-teach-recording/SKILL.md) |
| Find a specific subcommand or flag | Run `"$kiseki_exe" <family> --help` | [Command index](references/features.md) |
| Edit C++ / WebUI / skill source code | Read architecture + test checklist | [Architecture](references/architecture.md), [Testing](references/testing.md) |

---

## Step 1: Locate `$kiseki_exe` (Run Once)

From the repository root:

```bash
python3 skills/kiseki-project/scripts/inspect_runtime.py --probe
```

Read `executable`, `executionPlatform`, `checks.modes`, and `checks.capabilities` from the JSON output, then store:
- `kiseki_exe` = the returned `executable` path (quote it in commands; pass `--exe <path>` only if overriding).
- `run_dir` = a fresh ignored artifact directory for this task (e.g. `artifacts/live-test/<task-id>`).

Platform rules (keep simple):
- **WSL → Windows target:** use the Windows `.exe` returned by `inspect_runtime.py`.
- **Native macOS / Linux:** run on that host with its native binary (WSL is never proof of native Linux desktop behavior).
- **Do NOT rebuild C++** just to operate an app or inspect a bundle; rebuild only if the binary is missing, stale (warning in `inspect_runtime.py`), or you edited C++ code.

---

## Step 2: Pick ONE Mode & Lock Your State Card

Choose **one row** based on the user's request and lock these 4 values for the whole task:
`MODE` | `TARGET` (`pid` / `window_id`) | `ACTION FAMILY` | `VERIFY COMMAND`

| Mode | Discover target | Act with | Coordinates | Verify with (MUST match row) |
| --- | --- | --- | --- | --- |
| **Foreground (current desktop)** | `target list` / `observe ui` | `input key\|combo\|text\|mouse\|drag\|sequence` | Screen / virtual-screen (macOS global points) | `observe ui` or `screenshot window` / `screenshot desktop` |
| **Windows/X11 selected window** | `target list` → `target inspect` | `background window text\|key\|mouse\|drag` | Target client area | `background window screenshot` |
| **Linux isolated Xvfb desktop** | `background desktop status` / `start` | `background desktop launch\|text\|key\|mouse` | Isolated Xvfb display | `background desktop screenshot` |
| **Optional CUA background** | `background cua setup` (once) → `windows` | `background cua click\|text\|key\|hotkey\|drag\|draw\|call` | CUA `state` element tokens or latest screenshot pixels | `background cua state` / `background cua screenshot` |

> **Preference rule:** if `observe ui` (structured controls/text) can answer the step, run it **before** taking screenshots.

---

## Step 3: Execute the 3-Step Loop (`OBSERVE → ACT → VERIFY`)

Repeat until the user's goal is achieved:

1. **OBSERVE:** read current UI structure (`observe ui` / `background cua state`) or take a matching screenshot (`--output "$run_dir/before.png" --json`). Check window bounds and coordinate scale.
2. **ACT:** run the next action (use `input text --file` for literal UTF-8 text; use `macro validate` + `input sequence --file` for held keys, chords, or timed paths; keep all requested timing/path detail).
3. **VERIFY:** capture the **same mode's** state or screenshot (`after.png`) and confirm the expected change actually happened.

**If any command fails or nothing changed on screen:**
- **STOP.** Do NOT repeat a mutating command (`text`, `click`, `save`) blindly.
- Inspect current state first to check whether the action partially succeeded, hit the wrong window/focus, or needs a coordinate transform. See the recovery table in [Operating recipes](references/operating.md#error--exact-next-action).

---

## Step 4: Clean Up & Report

- Save all logs/screenshots under ignored `artifacts/` paths (never in the repo root).
- Stop only processes/servers/recorders that **you started for this task** (unless the user asked to keep them running).
- Report: (1) achieved state or code change, (2) concrete verification evidence actually run, and (3) any untested scope or platform limit. For code edits, run relevant tests + `git diff --check`.
