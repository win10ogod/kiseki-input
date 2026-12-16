# CUA Background Recipe (Zero-Guesswork Workflow)

Use this file whenever the task uses `kiseki background cua ...`.

## 5-Step Copy-Paste Workflow

Run these 5 steps in order. Do **not** skip steps or insert `setup` between Step 4 and Step 5.

```bash
# Step 1: Prepare CUA ONCE at workflow start (installs if missing, 24h update check, starts daemon)
"$kiseki_exe" background cua setup
"$kiseki_exe" background cua status

# Step 2: Name and start a dedicated session for this task
export KISEKI_CUA_SESSION="kiseki-task-<short-id>"
"$kiseki_exe" background cua session start

# Step 3: Discover target PID and window_id in CUA's namespace
"$kiseki_exe" background cua windows

# Step 4: Observe state (add --output FILE whenever you need a screenshot or will use x/y clicks)
"$kiseki_exe" background cua state --pid "$pid" --window-id "$win_id" --output "$run_dir/cua-before.png"

# Step 5: Act using the CURRENT snapshot's element_token (preferred) OR latest screenshot x/y, then re-observe
"$kiseki_exe" background cua click --pid "$pid" --window-id "$win_id" --element-token "$snapshot_id:$row"
"$kiseki_exe" background cua state --pid "$pid" --window-id "$win_id" --since latest --output "$run_dir/cua-after.png"

# Finish: end your named session (stop daemon ONLY if this task owns it and no more CUA work is needed)
"$kiseki_exe" background cua session end
```

---

## 6 Non-Negotiable CUA Rules

1. **Always address elements with `--element-token SNAPSHOT:N`** (or `--element-index N --snapshot-id SNAPSHOT`). Never send `--element-index` without `--snapshot-id`, and never reuse an old snapshot token after a newer tree read.
2. **Always capture before `x/y` actions:** `state` without `--output` takes no screenshot and leaves no pixel frame (`screenshot_context_missing`). Make `state --output` or `screenshot` the latest read before any `x/y` click or drag.
3. **Never trust `screenshot_scale` for `x/y` math:** `x/y` uses the pixels of the window's latest capture (`effective_ratio = screenshot_width / window_bounds.width`). Pass `--max-image-dimension 0` when native pixel precision is required.
4. **Read back after `text --element-token`:** re-observe the element's full value to verify whether text replaced or inserted at the caret.
5. **Never silently change `--delivery-mode`:** `--delivery-mode background|foreground` is an explicit user choice. Never switch a refused `background` action to `foreground` to hide an error.
6. **Never insert `setup` / `windows` / `launch` between a `state` snapshot and its action:** workflow-boundary commands may update/restart the daemon and invalidate snapshot IDs.

---

## Quick Lookup: Need / Error → Exact Command

| Need or Error | Exact command / action |
| --- | --- |
| Workflow does nothing / daemon unhealthy | `"$kiseki_exe" background cua health` (check WindowServer / session readiness) |
| `daemon is not running` | Run `"$kiseki_exe" background cua setup` (or check custom `KISEKI_CUA_SOCKET` owner) |
| `screenshot_context_missing` | Run `background cua state --pid "$pid" --window-id "$win_id" --output "$run_dir/frame.png"` right before the `x/y` action |
| Tree truncated or screenshot downscaled (stderr warning) | Re-run `state` with `--max-elements`, `--query`, `--timeout-ms`, `--full-output`, or `--max-image-dimension 0` |
| Named session expired (5 min idle) | Kiseki revives your `KISEKI_CUA_SESSION` and repeats the refused call once; a partly executed batch is not repeated, so check the window first. If it still fails, run `background cua session start` |
| Unknown argument or a new Driver tool | `"$kiseki_exe" background cua tools --json` → `describe <tool> --json` → `call <tool> --file request.json` (pass `session` inside JSON when needed). Older Drivers can use `tools` and `describe <tool>`. |
| Browser semantic automation | `"$kiseki_exe" background cua browser state\|prepare\|navigate\|click\|type\|dialog\|upload\|download\|pointer\|select --json ...` |
| Draw multi-segment path | `"$kiseki_exe" background cua draw ...` (each segment is a press-drag-release batched via `run_steps`; not one held stroke) |
| Screenshot only (skip tree walk) | `"$kiseki_exe" background cua screenshot --pid "$pid" --window-id "$win_id" --output "$run_dir/win.png"` (`.jpg`/`--format jpeg` only where Driver supports it, e.g. macOS 0.49.9) |
| Agent cursor overlay / theme | `background cua feedback status\|enable\|disable\|motion\|preset`; themes via `cursor-theme -- list` and `theme --json '{"theme_id":"cua.default"}'` |
| Skip / disable automatic updates | `--no-update` for one setup, or `KISEKI_CUA_AUTO_UPDATE=0`; exact pin via `KISEKI_CUA_DRIVER`, `CUA_DRIVER_RS_VERSION`, or `KISEKI_CUA_SOCKET` |

---

## Lifecycle & Safety Notes (Reference Only)

- `setup`, `windows`, and `launch` prepare the workflow (install missing Driver over HTTPS TLS 1.2+, check updates at most once per 24 hours via cache, start daemon). `status` is read-only.
- Kiseki-started installs/updates opt out of `cua-driver connect`, `cua-driver test`, shell PATH edits on update, and the Windows elevated logon task.
- If `setup` reports a warning (e.g. offline update check), keep the warning in your report; an installed Driver remains usable.
- Full contract and Driver version details: [docs/cua.md](../../../docs/cua.md).
