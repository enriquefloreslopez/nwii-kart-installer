#!/usr/bin/env python3
"""Upscale Mario Kart Wii UI textures (I4/I8/IA4/IA8/RGB565/RGB5A3/RGBA8/CMPR)
to texture-pack replacements (PNG, optionally ASTC).

Python 3 + numpy + Pillow only.  No network, no GPU.

Hashing/TPL parsing mirror texpack.py so replacement names match the runtime
(tex_<w>x<h>_<fmt>_<fnv64-of-raw>.png).

usage: upscale.py <extracted game dir> <out dir> [extra paths...]
             [--scale 4] [--astcenc PATH] [--astc-only] [--limit N] [--only REGEX]
             [--verbose] [--budget-report] [--legacy]
"""
import argparse
import os
import re
import struct
import subprocess
import shutil
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from u8 import yaz0, u8  # safe: no bmg dependency

# ---- copied from texpack (avoid importing bmg) ----
BLOCK = {0: (8, 8, 4), 1: (8, 4, 8), 2: (8, 4, 8), 3: (4, 4, 16),
         4: (4, 4, 16), 5: (4, 4, 16), 6: (4, 4, 32),
         8: (8, 8, 4), 9: (8, 4, 8), 10: (4, 4, 16), 14: (8, 8, 4)}
DECODABLE = {0, 1, 2, 3, 4, 5, 6, 14}


def data_size(w, h, fmt):
    bw, bh, bpp = BLOCK[fmt]
    return ((w + bw - 1) // bw) * ((h + bh - 1) // bh) * bw * bh * bpp // 8


def fnv64(b):
    h = 14695981039346656037
    m = (1 << 64) - 1
    n = len(b) - len(b) % 8
    for i in range(0, n, 8):
        h = ((h ^ struct.unpack_from('<Q', b, i)[0]) * 1099511628211) & m
    for c in b[n:]:
        h = ((h ^ c) * 1099511628211) & m
    return h


def tpl_images(data):
    if len(data) < 12:
        return
    n, tab = struct.unpack('>II', data[4:12])
    for i in range(n):
        if tab + 8 * i + 8 > len(data):
            break
        ih, _ = struct.unpack('>II', data[tab + 8 * i:tab + 8 * i + 8])
        if ih == 0 or ih + 12 > len(data):
            continue
        h, w, fmt, off = struct.unpack('>HHII', data[ih:ih + 12])
        if fmt not in BLOCK:
            continue
        sz = data_size(w, h, fmt)
        if off + sz <= len(data):
            yield w, h, fmt, data[off:off + sz]


# ---- GX tiling: plain row-major inside each block (no 2x2 sub-tile swizzle) ----
_OFFSET_CACHE = {}


def _offsets(bw, bh, bpp_bytes):
    key = (bw, bh, bpp_bytes)
    if key in _OFFSET_CACHE:
        return _OFFSET_CACHE[key]
    idx = np.zeros((bh, bw, bpp_bytes), dtype=np.int64)
    for ly in range(bh):
        for lx in range(bw):
            base = (ly * bw + lx) * bpp_bytes
            for k in range(bpp_bytes):
                idx[ly, lx, k] = base + k
    _OFFSET_CACHE[key] = idx
    return idx


def _untile_words(raw, w, h, bw, bh, bpp_bytes):
    blocks_x = (w + bw - 1) // bw
    blocks_y = (h + bh - 1) // bh
    bb = bw * bh * bpp_bytes
    nb = blocks_x * blocks_y
    raw_blocks = np.frombuffer(raw[:nb * bb], dtype=np.uint8).reshape(nb, bb)
    ys, xs = np.mgrid[0:h, 0:w]
    by = (ys // bh)
    bx = (xs // bw)
    ly = (ys % bh)
    lx = (xs % bw)
    blk = (by * blocks_x + bx)
    idx = _offsets(bw, bh, bpp_bytes)  # (bh,bw,k)
    words = np.zeros((h, w), dtype=np.uint32)
    for k in range(bpp_bytes):
        words = (words << 8) | raw_blocks[blk, idx[ly, lx, k]]
    return words


def _untile_i4(raw, w, h):
    bw, bh = 8, 8
    blocks_x = (w + bw - 1) // bw
    blocks_y = (h + bh - 1) // bh
    raw_blocks = np.frombuffer(raw[:blocks_x * blocks_y * 32], dtype=np.uint8).reshape(blocks_x * blocks_y, 32)
    ys, xs = np.mgrid[0:h, 0:w]
    by = (ys // bh)
    bx = (xs // bw)
    ly = (ys % bh)
    lx = (xs % bw)
    blk = (by * blocks_x + bx)
    byte_idx = (ly * bw + lx) // 2
    nib = lx & 1  # 0 = even x -> high nibble, 1 = odd x -> low nibble
    byte = raw_blocks[blk, byte_idx]
    return np.where(nib == 0, byte >> 4, byte & 0xF).astype(np.uint32)


def _rgba(R, G, B, A):
    out = np.empty(R.shape + (4,), dtype=np.uint8)
    out[..., 0] = R
    out[..., 1] = G
    out[..., 2] = B
    out[..., 3] = A
    return out


def decode_gx(raw, w, h, fmt):
    if fmt == 0:  # I4, alpha == intensity
        v = _untile_i4(raw, w, h).astype(np.int32)
        v = (v * 255) // 15
        return _rgba(v, v, v, v)
    if fmt == 1:  # I8
        v = _untile_words(raw, w, h, 8, 4, 1).astype(np.uint8)
        return _rgba(v, v, v, v)
    if fmt == 2:  # IA4
        b = _untile_words(raw, w, h, 8, 4, 1).astype(np.int32)
        A = (b >> 4) * 255 // 15
        I = (b & 0xF) * 255 // 15
        return _rgba(I, I, I, A)
    if fmt == 3:  # IA8
        b = _untile_words(raw, w, h, 4, 4, 2).astype(np.uint32)
        A = (b >> 8) & 0xFF
        I = b & 0xFF
        return _rgba(I, I, I, A)
    if fmt == 4:  # RGB565
        b = _untile_words(raw, w, h, 4, 4, 2).astype(np.uint32)
        R = ((b >> 11) & 0x1F) * 255 // 31
        G = ((b >> 5) & 0x3F) * 255 // 63
        B = (b & 0x1F) * 255 // 31
        A = np.full(R.shape, 255, dtype=np.uint8)
        return _rgba(R, G, B, A)
    if fmt == 5:  # RGB5A3
        b = _untile_words(raw, w, h, 4, 4, 2).astype(np.uint32)
        top = b & 0x8000
        # top bit 0: A3 R4 G4 B4 at bits 12,8,4,0
        A3 = ((b >> 12) & 0x7) * 255 // 7
        R4 = ((b >> 8) & 0xF) * 255 // 15
        G4 = ((b >> 4) & 0xF) * 255 // 15
        B4 = (b & 0xF) * 255 // 15
        # top bit 1: R5 G5 B5 at bits 10,5,0
        R5 = ((b >> 10) & 0x1F) * 255 // 31
        G5 = ((b >> 5) & 0x1F) * 255 // 31
        B5 = (b & 0x1F) * 255 // 31
        R = np.where(top, R5, R4)
        G = np.where(top, G5, G4)
        B = np.where(top, B5, B4)
        A = np.where(top, 255, A3)
        return _rgba(R, G, B, A)
    if fmt == 6:  # RGBA8: block 4x4 = 64 bytes; [0:32) = (A,R) pairs row-major, [32:64) = (G,B) pairs
        bw, bh = 4, 4
        blocks_x = (w + bw - 1) // bw
        blocks_y = (h + bh - 1) // bh
        raw_blocks = np.frombuffer(raw[:blocks_x * blocks_y * 64], dtype=np.uint8).reshape(blocks_x * blocks_y, 64)
        ys, xs = np.mgrid[0:h, 0:w]
        by = (ys // bh)
        bx = (xs // bw)
        ly = (ys % bh)
        lx = (xs % bw)
        blk = (by * blocks_x + bx)
        i = (ly * bw + lx).astype(np.int64)
        A = raw_blocks[blk, 2 * i]
        R = raw_blocks[blk, 2 * i + 1]
        G = raw_blocks[blk, 32 + 2 * i]
        B = raw_blocks[blk, 32 + 2 * i + 1]
        return _rgba(R, G, B, A)
    if fmt == 14:  # CMPR
        return _decode_cmpr(raw, w, h)
    raise ValueError('unsupported fmt %d' % fmt)


# ---- signed distance field (exact Euclidean, separable) ----
def _edt1d(d0):
    n = d0.shape[0]
    d = d0.astype(np.float64).copy()
    v = np.zeros(n, dtype=np.int64)
    z = np.zeros(n + 1, dtype=np.float64)
    k = 0
    v[0] = 0
    z[0] = -np.inf
    z[1] = np.inf
    for q in range(1, n):
        while True:
            s = ((d[q] + q * q) - (d[v[k]] + v[k] * v[k])) / (2.0 * q - 2.0 * v[k])
            if s <= z[k]:
                k -= 1
            else:
                break
        k += 1
        v[k] = q
        z[k] = s
        z[k + 1] = np.inf
    out = np.empty(n, dtype=np.float64)
    k = 0
    for q in range(n):
        while z[k + 1] < q:
            k += 1
        dx = q - v[k]
        out[q] = d[v[k]] + dx * dx
    return out


def squared_edt2d(binary):
    h, w = binary.shape
    big = (h * h + w * w) + 1.0
    d0 = np.where(binary, 0.0, big).astype(np.float64)
    d = np.empty_like(d0)
    for j in range(w):
        d[:, j] = _edt1d(d0[:, j])
    out = np.empty_like(d)
    for i in range(h):
        out[i, :] = _edt1d(d[i, :])
    return np.sqrt(out)


def compute_sdf(alpha01):
    inside = alpha01 >= 0.5
    if inside.all():
        return np.full_like(alpha01, 1.0)
    if (~inside).all():
        return np.full_like(alpha01, -1.0)
    d_out = squared_edt2d(~inside)  # dist to nearest outside
    d_in = squared_edt2d(inside)  # dist to nearest inside
    return np.where(inside, d_out, -d_in)


def smoothstep(t):
    t = np.clip(t, 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def inpaint_opaque(rgb, alpha, iters=4):
    """Propagate nearest opaque colour into fully transparent texels."""
    rgb = rgb.copy()
    opaque = alpha > 0.5
    h, w = opaque.shape
    for _ in range(iters):
        for dy, dx in ((1, 0), (-1, 0), (0, 1), (0, -1)):
            neigh = np.zeros_like(opaque)
            nrgb = np.zeros_like(rgb)
            y0s = max(0, -dy)
            y1s = h + min(0, -dy)
            x0s = max(0, -dx)
            x1s = w + min(0, -dx)
            y0d = max(0, dy)
            y1d = h + min(0, dy)
            x0d = max(0, dx)
            x1d = w + min(0, dx)
            neigh[y0d:y1d, x0d:x1d] = opaque[y0s:y1s, x0s:x1s]
            nrgb[y0d:y1d, x0d:x1d] = rgb[y0s:y1s, x0s:x1s]
            cand = (~opaque) & neigh
            if cand.any():
                rgb[cand] = nrgb[cand]
                opaque[cand] = True
    return rgb


def pil_resize(arr01, nw, nh, resample):
    u8 = (np.clip(arr01, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)
    mode = 'L' if u8.ndim == 2 else 'RGB'
    im = Image.fromarray(u8, mode=mode).resize((nw, nh), resample)
    return np.asarray(im).astype(np.float64) / 255.0


def _decode_cmpr(raw, w, h):
    """GX DXT1 variant, vectorised per 4x4 sub-block."""
    blocks_x = (w + 7) // 8
    blocks_y = (h + 7) // 8
    num = blocks_x * blocks_y
    raw_blocks = np.frombuffer(raw[:num * 32], dtype=np.uint8).reshape(num, 32)
    out = np.zeros((h, w, 4), dtype=np.uint8)
    r5 = (np.arange(32, dtype=np.uint16) * 255 // 31).astype(np.uint8)
    g6 = (np.arange(64, dtype=np.uint16) * 255 // 63).astype(np.uint8)
    b5 = r5.copy()
    shift = np.array([6, 4, 2, 0], dtype=np.uint8)
    for by in range(blocks_y):
        for bx in range(blocks_x):
            bi = by * blocks_x + bx
            blk = raw_blocks[bi]
            for s in range(4):
                off = s * 8
                c0v = (int(blk[off]) << 8) | int(blk[off + 1])
                c1v = (int(blk[off + 2]) << 8) | int(blk[off + 3])
                ib = blk[off + 4:off + 8]
                # 2-bit indices, msb first: (4 texels per byte) x 4 bytes -> (4,4)
                idx = ((ib[:, None] >> shift) & 3).astype(np.int8)
                c0c = np.array([r5[(c0v >> 11) & 0x1F], g6[(c0v >> 5) & 0x3F], b5[c0v & 0x1F]], dtype=np.int32)
                c1c = np.array([r5[(c1v >> 11) & 0x1F], g6[(c1v >> 5) & 0x3F], b5[c1v & 0x1F]], dtype=np.int32)
                if c0v > c1v:
                    c2c = (2 * c0c + c1c) // 3
                    c3c = (c0c + 2 * c1c) // 3
                    alpha = np.full((4, 4), 255, dtype=np.uint8)
                else:
                    c2c = (c0c + c1c) // 2
                    c3c = np.array([0, 0, 0], dtype=np.int32)
                    alpha = np.where(idx == 3, 0, 255).astype(np.uint8)
                cols = np.stack([c0c, c1c, c2c, c3c], axis=0)  # (4,3)
                sel = np.clip(cols[idx], 0, 255).astype(np.uint8)  # (4,4,3)
                sbx = s % 2
                sby = s // 2
                x0 = bx * 8 + sbx * 4
                y0 = by * 8 + sby * 4
                region = out[y0:y0 + 4, x0:x0 + 4]
                region[..., :3] = sel
                region[..., 3] = alpha
    return out


def analyze_texture(rgba):
    h, w = rgba.shape[:2]
    std = float(rgba.astype(np.float64).std(axis=(0, 1)).max())

    if h > 1 or w > 1:
        edge_mask = np.zeros((h, w), dtype=bool)
        if w > 1:
            dx = np.abs(rgba[:, 1:, :].astype(np.int32) - rgba[:, :-1, :].astype(np.int32)).max(axis=-1) > 24
            edge_mask[:, :-1] |= dx
        if h > 1:
            dy = np.abs(rgba[1:, :, :].astype(np.int32) - rgba[:-1, :, :].astype(np.int32)).max(axis=-1) > 24
            edge_mask[:-1, :] |= dy
        edge_frac = float(edge_mask.mean())
    else:
        edge_frac = 0.0

    ncol = len(np.unique(rgba.reshape(-1, 4), axis=0))

    max_side = max(w, h)
    if max_side <= 64:
        bucket = 'b0'
    elif max_side <= 256:
        bucket = 'b1'
    else:
        bucket = 'b2'

    is_flat = (std < 6.0 and edge_frac < 0.02)
    is_tiny_grad = (bucket == 'b0' and std < 20.0 and ncol < 48)

    if is_flat or is_tiny_grad:
        cls = 'skip'
    elif edge_frac > 0.22 and ncol < 128:
        cls = 'hard'
    else:
        cls = 'soft'

    return std, edge_frac, ncol, bucket, cls


def process_texture(raw, w, h, fmt, nw, nh, out_dir, soft_frac_thresh=0.30, rgba_orig=None):
    if w < 1 or h < 1:
        return None
    rgba = rgba_orig if rgba_orig is not None else decode_gx(raw, w, h, fmt)
    if nw == w and nh == h:
        out = rgba
        sharp = False
    else:
        a = rgba[..., 3].astype(np.float64) / 255.0
        rgb = rgba[..., :3].astype(np.float64) / 255.0
        rgb_fill = inpaint_opaque(rgb, a, iters=4)
        soft = (a > 0.094) & (a < 0.910)  # strictly between thresholds (24/232)
        soft_frac = float(soft.mean())
        premul = rgb * a[..., None]
        premul_up = pil_resize(premul, nw, nh, Image.LANCZOS)
        if soft_frac > soft_frac_thresh:
            a_up = pil_resize(a, nw, nh, Image.LANCZOS)
            sharp = False
        else:
            sdf = compute_sdf(a)
            smin = float(sdf.min())
            smax = float(sdf.max())
            span = max(smax - smin, 1e-6)
            sdf_n = (sdf - smin) / span
            sdf_up = pil_resize(sdf_n, nw, nh, Image.BILINEAR)
            sdf_up = smin + sdf_up * span
            eff_scale = max(nw / w, nh / h)
            edge_w = 1.0 / (2.0 * eff_scale)
            a_up = smoothstep((sdf_up / edge_w + 1.0) / 2.0)
            sharp = True
        a_safe = np.maximum(a_up, 1e-4)
        rgb_up = np.clip(premul_up / a_safe[..., None], 0.0, 1.0)
        low = a_up < 0.01
        if low.any():
            fill_up = pil_resize(rgb_fill, nw, nh, Image.LANCZOS)
            rgb_up[low] = fill_up[low]
        out = np.empty((nh, nw, 4), dtype=np.uint8)
        out[..., 0:3] = (rgb_up * 255.0 + 0.5).astype(np.uint8)
        out[..., 3] = (a_up * 255.0 + 0.5).astype(np.uint8)
    h16 = fnv64(raw)
    name = 'tex_%dx%d_%d_%016x.png' % (w, h, fmt, h16)
    dst = os.path.join(out_dir, name)
    Image.fromarray(out, 'RGBA').save(dst)
    before = data_size(w, h, fmt)
    after = os.path.getsize(dst)
    return dst, after, before, sharp, name


def iter_brres_tex0(data):
    """Best-effort TEX0 scan inside a .brres member (optional)."""
    pos = 0
    while True:
        i = data.find(b'TEX0', pos)
        if i < 0 or i + 0x24 > len(data):
            break
        try:
            doff = struct.unpack('>I', data[i + 0x10:i + 0x14])[0]
            w = struct.unpack('>H', data[i + 0x1C:i + 0x1E])[0]
            hh = struct.unpack('>H', data[i + 0x1E:i + 0x20])[0]
            fmt = struct.unpack('>I', data[i + 0x20:i + 0x24])[0]
        except struct.error:
            pos = i + 4
            continue
        pos = i + 4
        if fmt not in DECODABLE or w == 0 or hh == 0 or w > 4096 or hh > 4096:
            continue
        sz = data_size(w, hh, fmt)
        for cand in (i + doff, doff):
            if cand + sz <= len(data):
                yield w, hh, fmt, data[cand:cand + sz]
                break


def main():
    ap = argparse.ArgumentParser(description='Upscale MKW UI textures for texture packs')
    ap.add_argument('game')
    ap.add_argument('out')
    ap.add_argument('extra', nargs='*', help='extra directories/files to scan for .szs')
    ap.add_argument('--scale', type=int, default=4)
    ap.add_argument('--astcenc', default=None, help='path to astcenc binary')
    ap.add_argument('--astc-only', action='store_true', help='delete PNG after ASTC encode')
    ap.add_argument('--limit', type=int, default=0, help='max textures to write')
    ap.add_argument('--only', default=None, help='regex filter on texture ident')
    ap.add_argument('--verbose', '-v', action='store_true', help='print skip reason per texture')
    ap.add_argument('--budget-report', action='store_true', help='print per class/bucket counts and MB')
    ap.add_argument('--legacy', action='store_true', help='restore old fixed --scale behavior')
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)

    astcenc = args.astcenc or shutil.which('astcenc-sse2') or shutil.which('astcenc')
    rx = re.compile(args.only) if args.only else None

    ui_dir = os.path.join(args.game, 'files', 'Scene', 'UI')
    scan_paths = ([ui_dir] if os.path.exists(ui_dir) else [args.game]) + args.extra
    szs = []
    for p in scan_paths:
        if os.path.isdir(p):
            for root, _dirs, files in os.walk(p):
                for f in files:
                    if f.endswith('.szs'):
                        szs.append(os.path.join(root, f))
        elif os.path.isfile(p) and p.endswith('.szs'):
            szs.append(p)

    written = 0
    skipped = 0
    before_bytes = 0
    after_bytes = 0
    seen = set()
    processed = 0

    budget_stats = {}
    budget_bytes = {}

    def log_skip(ident, reason):
        if args.verbose:
            print('[SKIP] %s: %s' % (ident, reason))

    base_game_dir = os.path.join(args.game, 'files') if os.path.exists(os.path.join(args.game, 'files')) else args.game

    for szs_path in szs:
        try:
            raw = open(szs_path, 'rb').read()
            files = u8(yaz0(raw))
        except Exception as e:
            if args.verbose:
                print('[SKIP] archive %s: failed to extract (%s)' % (szs_path, e))
            continue
        arc = os.path.relpath(szs_path, base_game_dir)
        for member, data in files.items():
            members = []
            if member.lower().endswith('.tpl') or member.lower().endswith('.brres'):
                members.append((member, data))
            for mname, mdata in members:
                try:
                    if mname.lower().endswith('.tpl'):
                        images = [(mname, w, h, fmt, rd)
                                  for (w, h, fmt, rd) in tpl_images(mdata)]
                    elif mname.lower().endswith('.brres'):
                        images = [(mname + '::TEX0', w, hh, fmt, rd)
                                  for (w, hh, fmt, rd) in iter_brres_tex0(mdata)]
                    else:
                        continue
                except Exception as e:
                    if args.verbose:
                        print('[SKIP] member %s in %s: parse error (%s)' % (mname, arc, e))
                    continue

                for item in images:
                    relpath, w, h, fmt, rd = item
                    processed += 1
                    h16 = fnv64(rd)
                    ident = '%s:%s %dx%d f%d %016x' % (arc, relpath or member, w, h, fmt, h16)

                    if fmt not in DECODABLE:
                        skipped += 1
                        log_skip(ident, 'unsupported format %d' % fmt)
                        continue
                    if len(rd) < data_size(w, h, fmt):
                        skipped += 1
                        log_skip(ident, 'data truncated (%d < %d)' % (len(rd), data_size(w, h, fmt)))
                        continue
                    if rx and not rx.search(ident):
                        skipped += 1
                        log_skip(ident, "does not match --only filter '%s'" % args.only)
                        continue

                    name = 'tex_%dx%d_%d_%016x.png' % (w, h, fmt, h16)
                    if name in seen:
                        skipped += 1
                        log_skip(ident, 'duplicate texture %s' % name)
                        continue

                    try:
                        rgba_orig = decode_gx(rd, w, h, fmt)
                    except Exception as e:
                        skipped += 1
                        log_skip(ident, 'decode exception (%s)' % e)
                        continue

                    std, edge_frac, ncol, bucket, cls = analyze_texture(rgba_orig)

                    if not args.legacy and cls == 'skip':
                        skipped += 1
                        budget_stats[(cls, bucket)] = budget_stats.get((cls, bucket), 0) + 1
                        log_skip(ident, 'budget classifier tagged skip (std=%.1f, edge=%.3f, ncol=%d)' % (std, edge_frac, ncol))
                        continue

                    if args.legacy:
                        nw = w * args.scale
                        nh = h * args.scale
                    else:
                        scale_map = {
                            ('hard', 'b0'): 3.0, ('hard', 'b1'): 2.0, ('hard', 'b2'): 1.5,
                            ('soft', 'b0'): 2.0, ('soft', 'b1'): 1.5, ('soft', 'b2'): 1.5,
                        }
                        s = scale_map[(cls, bucket)]
                        nw = min(int(round(w * s)), 3 * w)
                        nh = min(int(round(h * s)), 3 * h)
                        nw = max(w, nw)
                        nh = max(h, nh)

                    try:
                        res = process_texture(rd, w, h, fmt, nw, nh, args.out, rgba_orig=rgba_orig)
                    except Exception as e:
                        res = None
                        if args.verbose:
                            print('[SKIP] %s: processing exception (%s)' % (ident, e))

                    if res is None:
                        skipped += 1
                        log_skip(ident, 'processing returned None')
                        continue

                    dst, after, before, sharp, _ = res
                    seen.add(name)
                    written += 1
                    before_bytes += before
                    final_written_bytes = after

                    if astcenc:
                        astc_path = dst[:-4] + '.astc'
                        is_opaque = (rgba_orig[..., 3].min() == 255)

                        if args.legacy:
                            block = '4x4' if sharp else '6x6'
                            astc_flags = [block, '-medium']
                        else:
                            astc_cfg = {
                                ('hard', 'b0'): ('4x4', ['-thorough', '-perceptual']),
                                ('hard', 'b1'): ('5x5', ['-thorough', '-perceptual']),
                                ('hard', 'b2'): ('6x6', ['-medium', '-perceptual']),
                                ('soft', 'b0'): ('5x5', ['-medium', '-perceptual']),
                                ('soft', 'b1'): ('6x6', ['-medium', '-perceptual']),
                                ('soft', 'b2'): ('8x8', ['-medium']),
                            }
                            block, flags = astc_cfg[(cls, bucket)]
                            astc_flags = [block] + flags
                            if is_opaque:
                                astc_flags += ['-esw', 'rgb1']

                        cmd = [astcenc, '-cl', dst, astc_path] + astc_flags
                        try:
                            subprocess.run(cmd, check=True,
                                           stdout=subprocess.DEVNULL,
                                           stderr=subprocess.DEVNULL)
                            astc_size = os.path.getsize(astc_path)
                            if args.astc_only:
                                os.remove(dst)
                                final_written_bytes = astc_size
                            else:
                                final_written_bytes = after + astc_size
                        except Exception as e:
                            final_written_bytes = after
                            if args.verbose:
                                print('[WARN] ASTC encode failed for %s: %s' % (dst, e))

                    after_bytes += final_written_bytes
                    budget_stats[(cls, bucket)] = budget_stats.get((cls, bucket), 0) + 1
                    budget_bytes[(cls, bucket)] = budget_bytes.get((cls, bucket), 0) + final_written_bytes

                    if written % 25 == 0:
                        print('wrote %d ... last: %s' % (written, os.path.basename(dst)))
                    if args.limit and written >= args.limit:
                        break
                if args.limit and written >= args.limit:
                    break
            if args.limit and written >= args.limit:
                break
        if args.limit and written >= args.limit:
            break

    print('upscale done: wrote %d textures (%d skipped/scanned %d)' % (written, skipped, processed))
    print('bytes before: %d  after: %d (%.1fx)' % (before_bytes, after_bytes,
          (after_bytes / before_bytes) if before_bytes else 0.0))

    if args.budget_report:
        print('\n--- Budget Report ---')
        print('%-6s %-6s %8s %12s' % ('Class', 'Bucket', 'Count', 'Size (MB)'))
        tot_cnt = 0
        tot_mb = 0.0
        for c in ['hard', 'soft', 'skip']:
            for b in ['b0', 'b1', 'b2']:
                cnt = budget_stats.get((c, b), 0)
                sz_mb = budget_bytes.get((c, b), 0) / (1024.0 * 1024.0)
                tot_cnt += cnt
                tot_mb += sz_mb
                print('%-6s %-6s %8d %12.2f' % (c, b, cnt, sz_mb))
        print('%-13s %8d %12.2f' % ('Total', tot_cnt, tot_mb))


if __name__ == '__main__':
    main()
