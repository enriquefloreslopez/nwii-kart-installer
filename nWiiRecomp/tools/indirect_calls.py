#!/usr/bin/env python3
"""Turn indirect calls (bctrl) into host calls.

The recompiler emits `bctrl` as "store the target in ctx.pc and return": the
host stack unwinds, frame by frame, down to run_game's dispatcher, which calls
the target; when the target returns, the dispatcher re-enters the caller
through its reentry switch, and every caller further up is re-entered the
same way as the chain returns. C++ code (virtual calls, pointers to
functions) does this constantly, so a large part of the game thread went to
the dispatcher, setjmp, callback polls and reloading registers.

This pass makes each bctrl call the target directly through
nw_call_indirect(), a lookup in the dispatch table with a small cache, and
continue in place when the call returns to the expected address. Targets
that are not a known entry point (runtime-generated code) still go through
the dispatcher as before.

Run after gpr_locals.py: indirect_calls.py <export dir>. Files already
processed are skipped.
"""
import re
import sys
from pathlib import Path

MARK = "// indirect_calls: processed\n"
FUNC_RE = re.compile(r"^(?:static )?void [A-Za-z_]\w*\(CPUContext& ctx\) \{$", re.M)

# ctx.lr = RET; // save return address
# if (ctx.ctr) { ctx.pc = ctx.ctr; <return> } else nwii::runtime::note_null_call(SITE, ctx.lr);
BCTRL_RE = re.compile(
    r"ctx\.lr = (0x[0-9A-Fa-f]+); // save return address\n(\s*)"
    r"if \((ctx\.ctr|cctr)\) \{ ctx\.pc = \3; (\{ \(void\)NW_F; return; \}|return;) \} else ")

DECL = "extern \"C\" bool nw_call_indirect(CPUContext& ctx);\n"

HELPER = r'''

// indirect_calls: bctrl targets called from the call site (see
// nWiiRecomp/tools/indirect_calls.py). Returns false when the target is not
// an entry point; the caller then returns to the dispatcher as before.
#if defined(__clang__)
#pragma clang optimize on
#endif
extern "C" bool nw_call_indirect(CPUContext& ctx) {
    uint32_t target = ctx.pc;
    if ((target & 0xF0000000) == 0xC0000000) target = (target & 0x0FFFFFFF) | 0x80000000;
    else if ((target & 0xF0000000) == 0xD0000000) target = (target & 0x0FFFFFFF) | 0x90000000;
    else if (target < 0x80000000) target |= 0x80000000;
    struct Entry { uint32_t pc; bool returns_to_lr; void (*fn)(CPUContext&); };
    static Entry s_cache[16384];
    Entry& e = s_cache[(target >> 2) & 16383];
    if (e.pc != target || !e.fn) {
        const auto* end = dispatch_table + sizeof(dispatch_table) / sizeof(dispatch_table[0]);
        const auto* d = std::lower_bound(dispatch_table, end, target,
            [](const DispatchEntry& entry, uint32_t address) { return entry.address < address; });
        if (d == end || d->address != target) return false;
        e = {target, d->returns_to_lr, d->function};
    }
    // Copied out first: a nested call can refill this slot.
    void (*const fn)(CPUContext&) = e.fn;
    const bool returns_to_lr = e.returns_to_lr;
    ctx.pc = target;
    fn(ctx);
    if (returns_to_lr) ctx.pc = ctx.lr;
    return true;
}
'''


def process(path):
    src = path.read_text(encoding="utf-8")
    if MARK in src:
        return 0
    n = 0

    def sub(m):
        nonlocal n
        n += 1
        ret, ind, ctr, exit_ = m.group(1), m.group(2), m.group(3), m.group(4)
        if "NW_F" in exit_:
            call = "(NW_F, nw_pp = nw_call_indirect(ctx), NW_R, nw_pp)"
        else:
            call = "nw_call_indirect(ctx)"
        return (f"ctx.lr = {ret}; // save return address\n{ind}"
                f"if ({ctr}) {{ ctx.pc = {ctr}; if (!{call} || ctx.pc != {ret}) {exit_} }} else ")

    out = BCTRL_RE.sub(sub, src)
    if n:
        m = FUNC_RE.search(out)
        out = out[:m.start()] + DECL + out[m.start():]
    path.write_text(MARK + out, encoding="utf-8")
    return n


def main():
    root = Path(sys.argv[1])
    main_out = root / "main_output.cpp"
    text = main_out.read_text(encoding="utf-8")
    if "nw_call_indirect" not in text:
        main_out.write_text(text + HELPER, encoding="utf-8")
    total = sum(process(f) for f in sorted(root.glob("output_*.cpp")))
    print(f"indirect_calls: {total} bctrl sites now call their target directly")


if __name__ == "__main__":
    main()
