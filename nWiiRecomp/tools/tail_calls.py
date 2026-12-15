#!/usr/bin/env python3
"""Call tail-call targets directly instead of unwinding to the dispatcher.

A guest tail call -- `b <function>` or `bctr` -- was generated as

    ctx.pc = TARGET; { <write back registers>; return; }

which returns from every recompiled frame on the C++ stack up to run_game.
The dispatcher then runs TARGET, and when it returns (ctx.pc = lr) dispatches
lr, re-entering the caller in the middle (through its entry switch, all its
locals reloaded from ctx); that frame's return dispatches the next one, and so
on down the whole guest call stack. In a Mario Kart Wii race that was ~315,000
dispatches a second (~12,000 a frame), most of them such re-entries.

This pass turns those exits into calls:

    ctx.pc = 0xT; { <write back>; if (nw_tail_depth < 16) { ++nw_tail_depth;
        FUNC_T(ctx); --nw_tail_depth; } return; }
    ctx.pc = cctr; { <write back>; if (nw_tail_depth < 16) { ++nw_tail_depth;
        (void)nw_call_indirect(ctx); --nw_tail_depth; } return; }

When the callee returns, ctx.pc is the return address the caller of this
function expects, so the caller simply continues. Anything else (a thread
switch, an unknown target: nw_call_indirect leaves ctx.pc alone and returns
false) still unwinds to the dispatcher, exactly as before. The depth limit
bounds the extra C++ stack for chains of tail calls (and for loops made of
tail calls or of jumps through a jump table); past it the old path is taken.
run_game resets nw_tail_depth, since a longjmp to it skips the decrements.

Direct targets must be function entries (g_func_bounds in main_output.cpp);
a branch to the function's own entry is left alone (a loop, not a call).

Run after the other passes: tail_calls.py <export dir>. Files already
processed are skipped.
"""
import re
import sys
from pathlib import Path

MARK = "// tail_calls: processed\n"
MAX_DEPTH = 16
DECL = ("extern \"C\" bool nw_call_indirect(CPUContext& ctx);\n"
        "extern \"C\" uint32_t nw_tail_depth;\n")
FUNC_RE = re.compile(r"^void (\w+)\(CPUContext& ctx\) \{\n", re.M)
ENTRY_RE = re.compile(r"if \(!NW_LIKELY\(ctx\.pc == 0x([0-9A-F]{8})\)\)")
DIRECT_RE = re.compile(r"^(    ctx\.pc = 0x([0-9A-F]{8}); \{ \(void\)(.*?); )return; \}$", re.M)
INDIRECT_RE = re.compile(r"^(    ctx\.pc = cctr; \{ \(void\)(.*?); )return; \}$", re.M)


def load_targets(main_src):
    starts = {}
    for a, name in re.findall(r"\{0x([0-9A-F]{8}), 0x[0-9A-F]{8}, (\w+)\}", main_src):
        starts[a] = name
    lr = {}
    for a, name, flag in re.findall(r"\{0x([0-9A-F]{8}), (\w+), (true|false)\}", main_src):
        lr[a] = (name, flag == "true")
    targets = {}
    for a, name in starts.items():
        if a in lr and lr[a][0] == name:
            targets[a] = (name, lr[a][1])
    return targets


def guarded(call):
    return (f"if (nw_tail_depth < {MAX_DEPTH}) {{ ++nw_tail_depth; {call} --nw_tail_depth; }} ")


def patch(src, targets):
    funcs = list(FUNC_RE.finditer(src))
    pieces, last, nd, ni = [], 0, 0, 0
    for idx, fm in enumerate(funcs):
        end = funcs[idx + 1].start() if idx + 1 < len(funcs) else len(src)
        body = src[fm.end():end]
        em = ENTRY_RE.search(body)
        own = em.group(1) if em else None

        def direct(m):
            nonlocal nd
            t = m.group(2)
            if t == own or t not in targets:
                return m.group(0)
            name, returns_to_lr = targets[t]
            call = f"{name}(ctx);" + (" ctx.pc = ctx.lr;" if returns_to_lr else "")
            nd += 1
            return m.group(1) + guarded(call) + "return; }"

        def indirect(m):
            nonlocal ni
            ni += 1
            return m.group(1) + guarded("(void)nw_call_indirect(ctx);") + "return; }"

        body = DIRECT_RE.sub(direct, body)
        body = INDIRECT_RE.sub(indirect, body)
        pieces.append(src[last:fm.end()])
        pieces.append(body)
        last = end
    pieces.append(src[last:])
    return "".join(pieces), nd, ni


def main():
    root = Path(sys.argv[1])
    targets = load_targets((root / "main_output.cpp").read_text(encoding="utf-8"))
    td = ti = 0
    for f in sorted(root.glob("output_*.cpp")):
        src = f.read_text(encoding="utf-8")
        if MARK in src:
            continue
        out, nd, ni = patch(src, targets)
        if nd or ni:
            m = re.search(r"^(?:static )?void [A-Za-z_]\w*\(CPUContext& ctx\) \{$", out, re.M)
            out = MARK + out[:m.start()] + DECL + out[m.start():]
            f.write_text(out, encoding="utf-8")
            td += nd
            ti += ni
    print(f"tail_calls: {td} direct and {ti} indirect tail calls now called in place")


if __name__ == "__main__":
    main()
