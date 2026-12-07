# Recording Lifecycle (Step-by-Step)

Use the native executable for the host being recorded (WSL → Windows `.exe`; macOS/Linux → native binary on that GUI host).

## Step 1: Start a New Recording (Fresh Paths Every Time)

```bash
mkdir -p artifacts/teach
bundle=$(mktemp -d artifacts/teach/teach-XXXXXXXX)
state_file="${bundle}.state.json"
"$kiseki_exe" teach record --output "$bundle" --state-file "$state_file" --title "Task demonstration" --text "The user's actual goal"
```

Rules:
- Save `$bundle`, `$state_file`, and the returned worker PID/log. Never reuse or delete another task's active state file.
- `--state-file` is a supported control option (hidden from ordinary `--help`) following `kiseki-teach-active-recording` schema v1.
- Default `--duration-ms` is `0` (record until stopped). Set `--duration-ms` only when a maximum bound or smoke test is requested.
- `--event-poll-ms` controls queue draining / fallback polling, not native OS hook rate.
- Starting `teach record` only launches the detached worker; the bundle is **not** complete until finalized in Step 2.

---

## Step 2: Check Status, Stop Safely, and Validate

```bash
python3 skills/kiseki-teach-recording/scripts/recording_control.py status --state-file "$state_file" --bundle "$bundle"
python3 skills/kiseki-teach-recording/scripts/recording_control.py stop --state-file "$state_file" --bundle "$bundle" --wait-ms 15000
python3 skills/kiseki-teach-recording/scripts/validate_bundle.py "$bundle"
```

State meanings (`recording_control.py` JSON `state` field):

| `state` value | Meaning | Next step |
| --- | --- | --- |
| `active-state-present` | Matching state file exists (not yet stopped) | Wait for demo to finish, then run `recording_control.py stop` |
| `stop-requested` | Stop file exists; worker may still be flushing | Check worker log/PID, repeat `status` or `stop --wait-ms 15000` |
| `finalized` | Active state gone and bundle completed | Run `validate_bundle.py "$bundle"` |
| `bundle-incomplete` / error | Missing or mismatched state | Inspect log and files; **NEVER** delete state or run `teach record` as a stop |

---

## Step 3: Optional Annotation & Audio Transcription

Run ONLY when requested by the task (never create placeholder media or transcripts):

```bash
# Annotate an existing frame or event index from the validated bundle
"$kiseki_exe" teach annotate --session "$bundle" --frame-index 0 --text "Describe the verified state in this frame"

# Transcribe a real audio file (optional; --no-download keeps it offline)
"$kiseki_exe" teach transcribe --audio-file "$audio_file" --output "$bundle/media/transcript.json"
```

Notes:
- Creating a transcript file after finalization does **not** automatically edit `manifest.media`; report it accurately as a supporting artifact unless re-attached through the bundle workflow.
- The default transcriber downloads `Systran/faster-whisper-large-v3` into `vendor/models/Systran/faster-whisper-large-v3` only when missing and allowed; text-only bundles and bundle inspection never need it.
- During macOS recording + native probe tests, pass `--skip-capture` to the probe and run its separate four-corner screenshot check afterward.
