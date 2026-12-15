#!/usr/bin/env python3
"""Run the SDK's paired-single matrix routines natively.

PSMTXConcat, PSMTXCopy, PSMTXMultVec and PSMTXIdentity (mtx.a) are leaf
routines that games call thousands of times a frame. Recompiled, each call
loads and stores dozens of guest registers around a few multiply-adds; in a
Mario Kart Wii race they were ~2% of the game thread. The native versions
(nWiiRuntime/src/hle/native_mtx.cpp) give bit-identical results. The AXFX
reverb's per-frame process (native_axfx.cpp, another ~2%) is hooked the same
way.

This pass finds the routines by their first instruction words, given as
SHA-256 digests (no game or SDK code in this file: the SDK code is the same
in every game; words that hold game-specific addresses are wildcards, zero
in the digest) and adds at the function entry:

    if (ctx.pc == <entry> && nw_native_X(ctx)) { ctx.pc = ctx.lr; return; }

The native function returns false (and the recompiled body runs) when an
operand is not plain RAM.

Run after the other passes: native_math.py <export dir>. Files already
processed are skipped.
"""
import hashlib
import re
import sys
from pathlib import Path

MARK = "// native_math: processed\n"
# native function -> (words, wildcard positions, SHA-256 of the words as
# big-endian 32-bit values with the wildcards set to zero). Tried in order.
ROUTINES = {
    "nw_native_PSMTXConcat": (14, (4, 7),
                              "6d1439a7f57cf834f8c89036ee3a749208738dc728d622459e16ecdbdbad5ced"),
    "nw_native_PSMTXCopy": (13, (),
                            "16a1071dcfbc5fc2775a7b929ee6903ac5ab4d946af9119d57f5c8b823f41df1"),
    "nw_native_PSMTXMultVec": (11, (),
                               "4765bd595288f1ac42c77f118154f934bc1ffb61bbcf17cc011db429bd9c7dfb"),
    "nw_native_PSMTXIdentity": (11, (0, 1),
                                "daf477ec23981e1b069cd5af744a4886c2f0951a5bd9ed7e970af97595a48e7a"),
    # AXFX reverb, per-frame process (nWiiRuntime/src/hle/native_axfx.cpp).
    "nw_native_AXFXReverbProcess": (14, (4,),
                                    "e157dc4b9590f56496592f021ffe55f4ad59cbeb8c950997f2db3f0f0ec8e8b2"),
}
FUNC_RE = re.compile(r"^void (\w+)\(CPUContext& ctx\) \{\n", re.M)
INSN_RE = re.compile(r"^    // 0x([0-9A-F]{8}): ([0-9A-F]{8})$", re.M)


def digest(words, wildcards):
    return hashlib.sha256(b"".join(
        (0 if k in wildcards else int(w, 16)).to_bytes(4, "big")
        for k, w in enumerate(words))).hexdigest()


def patch(src):
    found = []
    funcs = list(FUNC_RE.finditer(src))
    for idx, fm in enumerate(funcs):
        end = funcs[idx + 1].start() if idx + 1 < len(funcs) else len(src)
        body = src[fm.end():end]
        longest = max(n for n, _, _ in ROUTINES.values())
        first = [m for _, m in zip(range(longest), INSN_RE.finditer(body))]
        for native, (n, wild, sha) in ROUTINES.items():
            words = first[:n]
            if len(words) < n:
                continue
            if digest([m.group(2) for m in words], wild) == sha:
                found.append((fm.end(), native, words[0].group(1), fm.group(1)))
                break
    for pos, native, addr, name in reversed(found):
        hook = (f"    if (NW_LIKELY(ctx.pc == 0x{addr}) && {native}(ctx)) "
                f"{{ ctx.pc = ctx.lr; return; }} // native_math\n")
        src = src[:pos] + hook + src[pos:]
        print(f"native_math: {name} (0x{addr}) -> {native}")
    return src, [n for _, n, _, _ in found]


def main():
    root = Path(sys.argv[1])
    total = 0
    for f in sorted(root.glob("output_*.cpp")):
        src = f.read_text(encoding="utf-8")
        if MARK in src:
            continue
        out, natives = patch(src)
        if natives:
            m = re.search(r"^(?:static )?void [A-Za-z_]\w*\(CPUContext& ctx\) \{$", out, re.M)
            decl = "".join(f"extern \"C\" bool {n}(CPUContext& ctx);\n" for n in sorted(set(natives)))
            out = MARK + out[:m.start()] + decl + out[m.start():]
            f.write_text(out, encoding="utf-8")
            total += len(natives)
    print(f"native_math: {total} routine(s) hooked")


if __name__ == "__main__":
    main()
