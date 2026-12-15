#!/usr/bin/env python3
import argparse
import os
import pathlib
import shutil
import sys
import numpy as np
from PIL import Image


def downscale_premultiplied_box(pack_arr, target_h, target_w):
    """
    Downscales an RGBA image array (H, W, 4) to (target_h, target_w, 4) using
    box filtering on premultiplied alpha, then un-premultiplies.
    """
    H, W, _ = pack_arr.shape
    pack_float = pack_arr.astype(np.float64)

    r = pack_float[..., 0]
    g = pack_float[..., 1]
    b = pack_float[..., 2]
    a = pack_float[..., 3]

    a_norm = a / 255.0
    r_pm = r * a_norm
    g_pm = g * a_norm
    b_pm = b * a_norm
    a_pm = a

    if H % target_h == 0 and W % target_w == 0:
        kh = H // target_h
        kw = W // target_w
        r_down_pm = r_pm.reshape(target_h, kh, target_w, kw).mean(axis=(1, 3))
        g_down_pm = g_pm.reshape(target_h, kh, target_w, kw).mean(axis=(1, 3))
        b_down_pm = b_pm.reshape(target_h, kh, target_w, kw).mean(axis=(1, 3))
        a_down = a_pm.reshape(target_h, kh, target_w, kw).mean(axis=(1, 3))
    else:
        pm_stack = np.dstack([r_pm, g_pm, b_pm, a_pm])
        channels_down = []
        for c in range(4):
            ch_img = Image.fromarray(pm_stack[..., c].astype(np.float32), mode="F")
            ch_down = ch_img.resize((target_w, target_h), Image.BOX)
            channels_down.append(np.array(ch_down, dtype=np.float64))
        r_down_pm, g_down_pm, b_down_pm, a_down = channels_down

    a_down_norm = a_down / 255.0
    nonzero = a_down_norm > 1e-8

    r_down = np.zeros_like(r_down_pm)
    g_down = np.zeros_like(g_down_pm)
    b_down = np.zeros_like(b_down_pm)

    r_down[nonzero] = np.clip(r_down_pm[nonzero] / a_down_norm[nonzero], 0.0, 255.0)
    g_down[nonzero] = np.clip(g_down_pm[nonzero] / a_down_norm[nonzero], 0.0, 255.0)
    b_down[nonzero] = np.clip(b_down_pm[nonzero] / a_down_norm[nonzero], 0.0, 255.0)
    a_down = np.clip(a_down, 0.0, 255.0)

    return np.dstack([r_down, g_down, b_down]), a_down


def process_texture_pair(pack_path, orig_path):
    with Image.open(pack_path) as img:
        pack_img = img.convert("RGBA")
        pack_arr = np.array(pack_img)

    with Image.open(orig_path) as img:
        orig_img = img.convert("RGBA")
        orig_arr = np.array(orig_img)

    orig_h, orig_w, _ = orig_arr.shape

    down_rgb, down_a = downscale_premultiplied_box(pack_arr, orig_h, orig_w)

    orig_float = orig_arr.astype(np.float64)
    orig_rgb = orig_float[..., :3]
    orig_a = orig_float[..., 3]

    # RGB MAE on pixels where either alpha > 16
    rgb_mask = (down_a > 16.0) | (orig_a > 16.0)
    if np.any(rgb_mask):
        rgb_mae = float(np.abs(down_rgb[rgb_mask] - orig_rgb[rgb_mask]).mean())
    else:
        rgb_mae = 0.0

    # Alpha MAE overall
    alpha_mae = float(np.abs(down_a - orig_a).mean())

    # Fraction of pixels whose alpha flips across 128
    flip_mask = (down_a >= 128.0) != (orig_a >= 128.0)
    flip_frac = float(flip_mask.mean())

    is_bad = (alpha_mae > 20.0) or (flip_frac > 0.05) or (rgb_mae > 24.0)

    return {
        "stem": pack_path.stem,
        "pack_path": pack_path,
        "orig_path": orig_path,
        "rgb_mae": rgb_mae,
        "alpha_mae": alpha_mae,
        "flip_frac": flip_frac,
        "is_bad": is_bad,
    }


def generate_sheet(results, sheet_path):
    worst_40 = results[:40]
    row_arrays = []

    for item in worst_40:
        with Image.open(item["pack_path"]) as img:
            pack_img = img.convert("RGBA")

        with Image.open(item["orig_path"]) as img:
            orig_img = img.convert("RGBA")

        pw, ph = pack_img.size
        orig_up = orig_img.resize((pw, ph), Image.NEAREST)

        orig_up_arr = np.array(orig_up, dtype=np.int16)
        pack_arr = np.array(pack_img, dtype=np.int16)

        diff_arr = np.abs(pack_arr - orig_up_arr).astype(np.uint8)
        diff_arr[..., 3] = 255  # Opaque alpha channel for difference display

        row_arr = np.hstack([np.array(orig_up), np.array(pack_img), diff_arr])
        row_arrays.append(row_arr)

    if not row_arrays:
        return

    max_w = max(r.shape[1] for r in row_arrays)
    padded_rows = []
    for r in row_arrays:
        if r.shape[1] < max_w:
            pad_width = max_w - r.shape[1]
            padded = np.pad(
                r, ((0, 0), (0, pad_width), (0, 0)), mode="constant", constant_values=0
            )
            padded_rows.append(padded)
        else:
            padded_rows.append(r)

    sheet_arr = np.vstack(padded_rows)
    sheet_dir = os.path.dirname(sheet_path)
    if sheet_dir:
        os.makedirs(sheet_dir, exist_ok=True)
    Image.fromarray(sheet_arr, mode="RGBA").save(sheet_path)


def main():
    parser = argparse.ArgumentParser(
        description="Verify upscaled textures against originals."
    )
    parser.add_argument(
        "--pack", required=True, type=str, help="Directory containing upscaled PNGs"
    )
    parser.add_argument(
        "--orig", required=True, type=str, help="Directory containing original TGAs"
    )
    parser.add_argument(
        "--sheet", type=str, default=None, help="Output PNG path for side-by-side sheet"
    )
    parser.add_argument(
        "--delete-bad",
        action="store_true",
        help="Move BAD pack files to DIR/rejected/",
    )

    args = parser.parse_args()

    pack_dir = pathlib.Path(args.pack)
    orig_dir = pathlib.Path(args.orig)

    if not pack_dir.is_dir():
        print(f"Error: --pack directory '{pack_dir}' does not exist.", file=sys.stderr)
        sys.exit(1)

    if not orig_dir.is_dir():
        print(f"Error: --orig directory '{orig_dir}' does not exist.", file=sys.stderr)
        sys.exit(1)

    pack_files = {p.stem: p for p in pack_dir.glob("*.png")}
    orig_files = {}
    for p in orig_dir.glob("*.[tT][gG][aA]"):
        orig_files[p.stem] = p

    common_stems = sorted(list(set(pack_files.keys()) & set(orig_files.keys())))

    if not common_stems:
        print("No matching texture stems found in both directories.")
        sys.exit(0)

    results = []
    for stem in common_stems:
        res = process_texture_pair(pack_files[stem], orig_files[stem])
        results.append(res)

    # Sort worst first: BAD items first, then by maximum relative threshold overflow
    results.sort(
        key=lambda x: (
            x["is_bad"],
            max(x["rgb_mae"] / 24.0, x["alpha_mae"] / 20.0, x["flip_frac"] / 0.05),
            x["rgb_mae"],
            x["alpha_mae"],
            x["flip_frac"],
        ),
        reverse=True,
    )

    # Print Table
    stem_max_len = max(len(r["stem"]) for r in results)
    stem_max_len = max(stem_max_len, 4)

    header = f"{'Status':<6} | {'Stem':<{stem_max_len}} | {'RGB MAE':>9} | {'Alpha MAE':>9} | {'Flip %':>8}"
    sep = f"{'-'*6}-+-{'-'*stem_max_len}-+-{'-'*9}-+-{'-'*9}-+-{'-'*8}"

    print(header)
    print(sep)
    for r in results:
        status = "BAD" if r["is_bad"] else "OK"
        flip_pct = r["flip_frac"] * 100.0
        print(
            f"{status:<6} | {r['stem']:<{stem_max_len}} | {r['rgb_mae']:9.2f} | {r['alpha_mae']:9.2f} | {flip_pct:7.2f}%"
        )

    bad_count = sum(1 for r in results if r["is_bad"])
    print(
        f"\nSummary: {len(results)} evaluated | {bad_count} BAD | {len(results) - bad_count} OK"
    )

    # Generate side-by-side sheet if requested
    if args.sheet:
        generate_sheet(results, args.sheet)
        print(f"Sheet written to {args.sheet}")

    # Move bad files if requested
    if args.delete_bad and bad_count > 0:
        rejected_dir = pack_dir / "rejected"
        rejected_dir.mkdir(parents=True, exist_ok=True)
        moved_count = 0
        for r in results:
            if r["is_bad"]:
                stem = r["stem"]
                for ext in [".png", ".astc"]:
                    f = pack_dir / f"{stem}{ext}"
                    if f.exists():
                        shutil.move(str(f), str(rejected_dir / f.name))
                        moved_count += 1
        print(f"Moved bad pack files ({moved_count} files) to {rejected_dir}")


if __name__ == "__main__":
    main()
