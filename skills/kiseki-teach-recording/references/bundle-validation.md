# Bundle Validation & Evidence Reading Guide

## Step 1: Run the Read-Only Validator

```bash
python3 skills/kiseki-teach-recording/scripts/validate_bundle.py "$bundle"
```

- Needs Python 3.9+ only; emits JSON on both success (exit `0`) and failure (exit `2`).
- Exit `0` proves **structural validity** (manifest schema v2, non-escaping non-symlink paths, unique indexes, exactly one timeline entry per selected keyframe and action, monotonic timeline, valid annotation targets, media/video keyframes). It does **not** prove the task succeeded visually or that a skill generalizes.
- Always check `warnings`, `eventCaptureMode`, and `eventSource`.

---

## Step 2: Read Files in This Exact Order (Low Cognitive Load)

1. `manifest.json` — title, capture mode/source, warnings, selected `keyframes[]`.
2. `instruction.txt` (if referenced/present) and `annotations.json` — human goal & corrections.
3. `actions.json` — compact normalized actions (read all relevant steps, including wheel, drags, key down/up, and **late completion steps**).
4. `timeline.json` + selected images in `keyframes/` — align key actions with visible UI state.
5. Referenced transcript / `events.jsonl` — open ONLY if timing, scan codes, repeat counts, or spoken instructions need clarification.

---

## Failure / Warning Lookup Table

| Validator Result | Exact Next Action |
| --- | --- |
| Active recorder or missing `manifest.json` / `SKILL.md` | Check original state/log via `recording_control.py status`; finalize before inspecting |
| Missing media or keyframe file | Report the missing artifact; never fabricate a placeholder |
| Symlink escape or path outside bundle | Reject as untrusted/corrupt bundle; do not read target outside bundle |
| Malformed JSON or broken index reference | Report the exact error; preserve original bundle if making an authorized repair in a copy |
| `incomplete-polling-fallback` warning | Use available actions/keyframes, but explicitly state short taps/wheel/repeats may be missing |
| Structure passes (`ok: true`) but goal is unclear | Check instruction, late actions, and final keyframes; ask only for essential missing intent |

Always label your conclusion with the actual verification depth achieved: **structural validation**, **visual inspection**, or **live replay verified**.
