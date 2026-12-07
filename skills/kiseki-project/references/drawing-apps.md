# Drawing & Canvas Checklist

Follow [Operating recipes](operating.md) for target discovery and mode selection, then run these 4 steps in order.

## 4-Step Canvas Workflow

### Step 1: Capture & Check App State Before Drawing
1. Capture the target window using the **same mode's** screenshot command (`--output "$run_dir/before.png" --json`).
2. Check 4 prerequisites before sending any stroke:
   - Visible canvas rectangle (do not draw onto toolbars or scrollbars).
   - Active tool (brush / pencil / line — read via `observe ui` if exposed).
   - Foreground color & opacity (must contrast with canvas; preserve user-requested color — use a high-contrast color only on an owned diagnostic canvas).
   - Brush size / active layer (not locked or hidden).
3. If tool or color is wrong, fix it within the workflow before drawing.

### Step 2: Lock Coordinate Conversion
Pick the one matching formula (do not guess):
- **Foreground `input drag` (Windows):** screen pixel = `coordinates.origin + image_pixel`.
- **Foreground `input drag` (macOS):** global point = `origin + image_pixel / scale` (Retina images are often 2×).
- **Selected window `background window drag`:** client pixel = `image_pixel - clientArea.origin`.
- **CUA `background cua draw`:** latest CUA screenshot pixels (`effective_ratio = screenshot_width / window_bounds.width`).

### Step 3: Execute the Stroke
Write points to `"$run_dir/points.txt"` (`x y` or `x y time_ms`), then run the command for your locked mode:

```bash
# Foreground continuous held stroke (best for dense paths):
"$kiseki_exe" input drag --file "$run_dir/points.txt" --backend system

# CUA target-routed segments (each segment is its own press-drag-release via run_steps):
"$kiseki_exe" background cua draw --pid "$pid" --window-id "$win_id" --file "$run_dir/points.txt"
```

Rules:
- For held modifiers/buttons across multiple moves, use `macro validate` + `input sequence --file` (schema: [native input](../../../docs/native-input.md)).
- If `background cua draw` rejects a dense path due to `--max-segments`, raise `--max-segments` explicitly — **never** silently thin the user's path or switch to foreground `input drag`.

### Step 4: Verify & Debug Blank Canvas
Capture `"$run_dir/after.png"` with the **same mode** and verify the requested shape in the target region (not just any random pixel change).

If the canvas is still blank, check in this exact order before retrying:
1. [ ] Correct target window & active focus/receiver?
2. [ ] Coordinates inside visible canvas (and Retina / `clientArea` conversion applied)?
3. [ ] Drawing tool selected (not Move / Selection / Eraser)?
4. [ ] Foreground color differs from background, opacity > 0%, layer unlocked?
5. [ ] Target app accepts this backend (if CUA returned `background_unavailable`, report it — do not switch modes silently)?
6. [ ] Did a partial stroke already land? Inspect `after.png` so you never double-draw over existing marks.

Keep `before.png`, `after.png`, and `points.txt` under `$run_dir`. Report whether the real cursor/focus moved when relevant (CUA overlay cursor ≠ real pointer).
