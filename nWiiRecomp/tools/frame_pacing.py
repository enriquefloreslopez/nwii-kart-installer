#!/usr/bin/env python3
"""Let a late frame start without waiting for the next display tick.

EGG::Display::beginFrame (Mario Kart Wii: 0x8020FD84) paces frames by
counting the display ticks since the last frame and sleeping on its queue
(OSSleepThread, woken once per tick) until mFrameRate ticks have passed.
It always sleeps at least once, so a frame that already took longer than its
mFrameRate ticks still waits for the next one. On the console frames fit in
a tick; here a race frame takes ~46 ms of game-thread work, and that wait
(8-15 ms a frame, the CPU idle) held the race at 18-20 fps. The game logic
advances once per frame, so it also slowed the game down.

This pass finds the loop by a SHA-256 digest of its instruction words (no
game code in this file) and adds, at its head:
when `elapsed` already reaches mFrameRate, skip the sleep. Frames shorter
than a tick (menus) wait exactly as before, and so does a late frame when a
lower-priority thread is ready to run (it would get no CPU time otherwise);
see nw_skip_frame_wait() in the runtime. NWII_STRICT_PACING=1 at run time
keeps the console behaviour.

Run after gpr_locals.py: frame_pacing.py <export dir>. Files already
processed are skipped.
"""
import hashlib
import re
import sys
from pathlib import Path

MARK = "// frame_pacing: processed\n"
# The loop: 9 words, SHA-256 of them as big-endian 32-bit values with word 4
# (the call, game-specific) set to zero. Word 3 is the loop head, word 4 a
# `bl`, word 5 the code after the call.
SIG_WORDS, SIG_WILD = 9, (4,)
SIG_SHA256 = "8842d27b0cc07f0e4e86a1294a457487776de2394e078446d9ef89237245d0c7"
INSN_RE = re.compile(r"^    // 0x([0-9A-F]{8}): ([0-9A-F]{8})$", re.M)
DECL = "extern \"C\" bool nw_skip_frame_wait(CPUContext& ctx);\n"


def patch(src):
    insns = list(INSN_RE.finditer(src))
    n = 0
    words = [bytes.fromhex(m.group(2)) for m in insns]
    zero = bytes(4)
    for i in range(len(insns) - SIG_WORDS + 1):
        window = b"".join(zero if k in SIG_WILD else words[i + k] for k in range(SIG_WORDS))
        if hashlib.sha256(window).hexdigest() != SIG_SHA256:
            continue
        if not insns[i + 4].group(2).startswith(("48", "49", "4A", "4B")):
            continue  # not a bl
        head = insns[i + 3].group(1)   # loop head
        after = insns[i + 5].group(1)  # after the call
        label = f"loc_{head}: ;\n"
        at = src.rfind(label, 0, insns[i + 3].start())
        if at < 0:
            continue
        # The locals pass keeps r30/r31 in g30/g31 when the function has them.
        fn_start = src.rfind("\nvoid ", 0, at)
        header = src[fn_start:src.find("\n", fn_start + 1)]
        body_head = src[fn_start:at]
        r30 = "g30" if re.search(r"\bg30 = ctx\.gpr\[30\]", body_head) else "ctx.gpr[30]"
        r31 = "g31" if re.search(r"\bg31 = ctx\.gpr\[31\]", body_head) else "ctx.gpr[31]"
        # The skipped call wrote the registers back to ctx, and the code after
        # it relies on that (lazy_flush.py drops later stores of unchanged
        # registers): a thread switch further on saved stale r1/r31 and the
        # thread resumed at address 0. Write them all back (NW_F) first.
        flush = "(void)NW_F; " if "#define NW_F" in body_head else ""
        check = (f"    // frame_pacing: the frame already took mFrameRate ticks: skip the sleep\n"
                 f"    if ({r30} >= (uint32_t)nw_rd8(ctx, nwb, {r31} + 8) && nw_skip_frame_wait(ctx)) "
                 f"{{ {flush}{r30} -= 1; goto loc_{after}; }}\n")
        pos = at + len(label)
        src = src[:pos] + check + src[pos:]
        n += 1
        print(f"frame_pacing: patched the loop at 0x{head} ({header.strip()[:40]})")
        break
    return src, n


def main():
    root = Path(sys.argv[1])
    total = 0
    for f in sorted(root.glob("output_*.cpp")):
        src = f.read_text(encoding="utf-8")
        if MARK in src:
            continue
        out, n = patch(src)
        if n:
            m = re.search(r"^(?:static )?void [A-Za-z_]\w*\(CPUContext& ctx\) \{$", out, re.M)
            out = MARK + out[:m.start()] + DECL + out[m.start():]
            f.write_text(out, encoding="utf-8")
            total += n
    print(f"frame_pacing: {total} beginFrame loop(s) patched")


if __name__ == "__main__":
    main()
