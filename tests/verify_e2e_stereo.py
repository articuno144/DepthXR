#!/usr/bin/env python3
"""
Automated Stereo 3D Quality & OpenXR Loopback Verification Analyzer.
Reads Left/Right PNG pairs captured from DepthXR's real OpenXR swapchains,
computes quantitative stereo disparity & coherence metrics, and renders
a 2x2 visual verification contact sheet (Left | Right / Anaglyph | Disparity Map).
"""

import argparse
import json
import math
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw


def analyze_stereo_pair(left_path: Path, right_path: Path, sheet_out: Path, max_disparity_pct: float) -> dict:
    img_l = Image.open(left_path).convert("RGB")
    img_r = Image.open(right_path).convert("RGB")
    assert img_l.size == img_r.size, f"Eye size mismatch: {img_l.size} vs {img_r.size}"
    w, h = img_l.size

    arr_l = np.asarray(img_l, dtype=np.float32)
    arr_r = np.asarray(img_r, dtype=np.float32)

    luma_l = 0.299 * arr_l[..., 0] + 0.587 * arr_l[..., 1] + 0.114 * arr_l[..., 2]
    luma_r = 0.299 * arr_r[..., 0] + 0.587 * arr_r[..., 1] + 0.114 * arr_r[..., 2]

    mean_luma_l = float(luma_l.mean())
    mean_luma_r = float(luma_r.mean())
    std_luma_l = float(luma_l.std())
    abs_diff = np.abs(arr_l - arr_r)
    mean_eye_diff = float(abs_diff.mean())
    p95_eye_diff = float(np.percentile(abs_diff, 95))

    # Measure patch-wise horizontal stereo disparity (in pixels) via normalized cross-correlation
    # across a grid of patches over the central 80% of the frame (avoiding screen edges).
    # Each eye moves a pixel by up to max_disparity_pct of the width, in opposite directions.
    max_shift = max(8, math.ceil(w * max_disparity_pct / 50.0) + 2)
    patch_shifts = []
    patch_corrs = []
    grid_rows, grid_cols = 4, 6
    y0, y1 = int(h * 0.12), int(h * 0.88)
    x0, x1 = int(w * 0.12), int(w * 0.88)
    ph = max(24, (y1 - y0) // grid_rows)
    pw = max(32, (x1 - x0) // grid_cols)

    # Downsample 2x if > 1280px wide for fast exact correlation
    scale = 2 if w > 1280 else 1
    ll = luma_l[::scale, ::scale]
    lr = luma_r[::scale, ::scale]
    sw = max_shift // scale
    pw_s, ph_s = pw // scale, ph // scale

    for r in range(grid_rows):
        for c in range(grid_cols):
            py = (y0 + r * ph) // scale
            px = (x0 + c * pw) // scale
            if px - sw < 0 or px + pw_s + sw >= ll.shape[1] or py + ph_s >= ll.shape[0]:
                continue
            tpl = ll[py:py + ph_s, px:px + pw_s]
            tpl_std = float(tpl.std())
            if tpl_std < 6.0:
                continue  # Skip flat untextured sky/solid patches
            tpl_norm = (tpl - tpl.mean()) / (tpl_std + 1e-6)

            best_corr = -1.0
            best_dx = 0
            for dx in range(-sw, sw + 1):
                cand = lr[py:py + ph_s, px + dx:px + dx + pw_s]
                c_std = float(cand.std())
                if c_std < 3.0:
                    continue
                cand_norm = (cand - cand.mean()) / (c_std + 1e-6)
                corr = float((tpl_norm * cand_norm).mean())
                if corr > best_corr:
                    best_corr = corr
                    best_dx = dx
            if best_corr > 0.65:
                patch_shifts.append(best_dx * scale)
                patch_corrs.append(best_corr)

    min_shift = float(min(patch_shifts)) if patch_shifts else 0.0
    max_s = float(max(patch_shifts)) if patch_shifts else 0.0
    disparity_span_px = max_s - min_shift
    mean_abs_shift_px = float(np.mean(np.abs(patch_shifts))) if patch_shifts else 0.0
    mean_ncc = float(np.mean(patch_corrs)) if patch_corrs else 0.0

    # Generate 2x2 Visual Verification Contact Sheet (scaled to 960px per quadrant for clean inspection)
    tw = min(960, w)
    th = int(round(h * (tw / w)))
    resamp = Image.Resampling.BILINEAR if hasattr(Image, "Resampling") else Image.BILINEAR

    vis_l = img_l.resize((tw, th), resamp)
    vis_r = img_r.resize((tw, th), resamp)

    # Red-Cyan Stereo Anaglyph
    anaglyph_arr = np.stack([arr_l[..., 0], arr_r[..., 1], arr_r[..., 2]], axis=-1).clip(0, 255).astype(np.uint8)
    vis_ana = Image.fromarray(anaglyph_arr).resize((tw, th), resamp)

    # Amplified |L - R| Stereo Disparity Heat Map
    diff_gray = np.clip(abs_diff.mean(axis=-1) * 5.0, 0, 255).astype(np.uint8)
    heat = np.stack([
        diff_gray,
        np.clip(diff_gray.astype(np.float32) * 0.55, 0, 255).astype(np.uint8),
        np.clip(255 - diff_gray, 0, 255).astype(np.uint8) // 3,
    ], axis=-1)
    vis_diff = Image.fromarray(heat).resize((tw, th), resamp)

    sheet = Image.new("RGB", (tw * 2, th * 2), (16, 16, 18))
    sheet.paste(vis_l, (0, 0))
    sheet.paste(vis_r, (tw, 0))
    sheet.paste(vis_ana, (0, th))
    sheet.paste(vis_diff, (tw, th))

    draw = ImageDraw.Draw(sheet)
    labels = [
        (12, 10, f"LEFT EYE ({w}x{h}) - OpenXR Swapchain"),
        (tw + 12, 10, f"RIGHT EYE ({w}x{h}) - OpenXR Swapchain"),
        (12, th + 10, f"RED-CYAN ANAGLYPH (Disparity Span: {disparity_span_px:.1f} px, Mean |dx|: {mean_abs_shift_px:.1f} px)"),
        (tw + 12, th + 10, f"STEREO DIFFERENCE HEATMAP (MAE: {mean_eye_diff:.2f}, NCC: {mean_ncc:.3f})"),
    ]
    for lx, ly, txt in labels:
        draw.rectangle([lx - 4, ly - 2, lx + len(txt) * 6 + 10, ly + 16], fill=(0, 0, 0))
        draw.text((lx, ly), txt, fill=(255, 240, 120))

    sheet_out.parent.mkdir(parents=True, exist_ok=True)
    sheet.save(sheet_out)

    # Strict true-3D stereo verification:
    # Requires real depth-dependent parallax variation across the scene (disparity_span_px >= 3.0),
    # NOT merely a uniform flat shift of a 2D menu!
    passed = (
        mean_luma_l > 5.0
        and std_luma_l > 5.0
        and mean_eye_diff > 0.35
        and mean_ncc > 0.72
        and len(patch_shifts) >= 4
        and disparity_span_px >= 3.0
    )

    return {
        "left_png": str(left_path),
        "right_png": str(right_path),
        "contact_sheet": str(sheet_out),
        "width": w,
        "height": h,
        "mean_luma_left": round(mean_luma_l, 2),
        "mean_luma_right": round(mean_luma_r, 2),
        "std_luma_left": round(std_luma_l, 2),
        "mean_eye_diff_rgb": round(mean_eye_diff, 3),
        "p95_eye_diff_rgb": round(p95_eye_diff, 3),
        "search_range_px": max_shift,
        "matched_patches": len(patch_shifts),
        "min_shift_px": round(min_shift, 2),
        "max_shift_px": round(max_s, 2),
        "disparity_span_px": round(disparity_span_px, 2),
        "mean_abs_shift_px": round(mean_abs_shift_px, 2),
        "mean_stereo_ncc": round(mean_ncc, 4),
        "stereo_verified": passed,
    }


def main():
    parser = argparse.ArgumentParser(description="Analyze DepthXR OpenXR stereo frame dumps")
    parser.add_argument("dump_dir", type=Path, help="Directory containing openxr_loopback_report.json & PNG dumps")
    parser.add_argument("--game-name", required=True, help="Game label for report & contact sheet")
    parser.add_argument("--max-disparity-pct", type=float, default=2.0,
                        help="max_disparity_pct of the game's DepthXR profile (default 2.0); "
                             "it sets how far apart the two eyes are searched for a match")
    args = parser.parse_args()

    rep_path = args.dump_dir / "openxr_loopback_report.json"
    if not rep_path.exists():
        print(f"[FAIL] Missing {rep_path}", file=sys.stderr)
        sys.exit(2)

    rep = json.loads(rep_path.read_text(encoding="utf-8"))
    captured = rep.get("captured", [])
    if not captured:
        print("[FAIL] OpenXR loopback report has 0 captured stereo frame pairs!", file=sys.stderr)
        sys.exit(2)

    # Evaluate all captured frames and pick the richest verified stereo 3D frame (avoiding bright 2D splash logos)
    safe_name = "".join(ch if ch.isalnum() or ch in ("_", "-") else "_" for ch in args.game_name)
    best_metrics = None
    best_score = -1.0
    best_entry = None
    verified_pairs = 0
    for entry in captured:
        lp = args.dump_dir / entry["left_png"]
        rp = args.dump_dir / entry["right_png"]
        if not lp.exists() or not rp.exists():
            continue
        tmp_sheet = args.dump_dir / f"_tmp_{safe_name}.png"
        m = analyze_stereo_pair(lp, rp, tmp_sheet, args.max_disparity_pct)
        verified_pairs += 1 if m["stereo_verified"] else 0
        score = (1000.0 if m["stereo_verified"] else 0.0) + m["disparity_span_px"] * 10.0 + m["mean_eye_diff_rgb"] * 5.0 + (entry.get("frame", 0) * 0.001)
        if score > best_score:
            best_score = score
            best_metrics = m
            best_entry = entry

    if best_metrics is None or best_entry is None:
        print(f"[FAIL] The report lists {len(captured)} stereo pairs, but none of their PNG files is in {args.dump_dir}",
              file=sys.stderr)
        sys.exit(2)
    sheet_p = args.dump_dir / f"{safe_name}_verification_sheet.png"
    metrics = analyze_stereo_pair(args.dump_dir / best_entry["left_png"], args.dump_dir / best_entry["right_png"],
                                  sheet_p, args.max_disparity_pct)
    tmp_p = args.dump_dir / f"_tmp_{safe_name}.png"
    if tmp_p.exists():
        tmp_p.unlink()
    metrics["selected_frame"] = best_entry.get("frame", 0)
    metrics["total_captured_pairs"] = len(captured)
    metrics["verified_pairs"] = verified_pairs
    metrics["game"] = args.game_name
    metrics["openxr_frames_ended"] = rep.get("frames_ended", 0)
    metrics["openxr_cylinder_frames"] = rep.get("stereo_cylinder_frames", 0)
    metrics["openxr_quad_frames"] = rep.get("stereo_quad_frames", 0)
    metrics["openxr_layer_type"] = best_entry.get("layer_type", "unknown")

    out_json = args.dump_dir / f"{safe_name}_metrics.json"
    out_json.write_text(json.dumps(metrics, indent=2), encoding="utf-8")
    print(json.dumps(metrics, indent=2))

    if not metrics["stereo_verified"]:
        print("[WARN] Frame did not pass strict stereo disparity threshold (may be a 2D menu screen).", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
