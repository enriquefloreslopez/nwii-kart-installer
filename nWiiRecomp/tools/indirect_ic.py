#!/usr/bin/env python3
"""Give every indirect call site its own one-entry inline cache.

indirect_calls.py and tail_calls.py route bctrl/bctr targets through
nw_call_indirect(ctx), which looks the target up in a shared hash cache and
calls it through one `blr`. Every indirect call of the game (virtual calls of
EGG/nw4r/the race objects) thus went through the same host branch, which the
branch predictor of the tablet's Cortex-A73 cannot predict well, and through
a 256 KB table that misses in L1.

This pass replaces each nw_call_indirect(ctx) in the generated code with
NW_CALL_IND(ctx): a lambda with its own static {pc, fn, returns_to_lr}. When
the target is the one this site saw last (most sites only ever call one or
two functions) it calls fn directly from the site; otherwise
nw_call_indirect_fill (main_output.cpp) does the usual lookup, refills the
site's entry and makes the call. Behaviour is unchanged: same function,
same ctx.pc on entry (only targets that need no address translation are
cached), same return handling.

Run after tail_calls.py: indirect_ic.py <export dir>. Files already
processed are skipped.
"""
import re
import sys
from pathlib import Path

MARK = "// indirect_ic: processed\n"
FUNC_RE = re.compile(r"^(?:static )?void [A-Za-z_]\w*\(CPUContext& ctx\) \{$", re.M)

DECL = r'''#ifndef NW_CALL_IND
struct NwIcSite { uint32_t pc; bool returns_to_lr; void (*fn)(CPUContext&); };
extern "C" bool nw_call_indirect_fill(CPUContext& ctx, NwIcSite* site);
// pc starts odd: never a branch target, so the first call always fills.
#define NW_CALL_IND(c) ([&]() -> bool { \
    static NwIcSite s_ic = {1, false, nullptr}; \
    if (NW_LIKELY((c).pc == s_ic.pc)) { \
        void (*const nw_f)(CPUContext&) = s_ic.fn; \
        const bool nw_l = s_ic.returns_to_lr; \
        nw_f(c); \
        if (nw_l) (c).pc = (c).lr; \
        return true; \
    } \
    return nw_call_indirect_fill((c), &s_ic); }())
#endif
'''

HELPER = r'''
// Shared target lookup of nw_call_indirect and the call-site caches: a
// direct-mapped cache in front of the binary search of dispatch_table, which
// also remembers targets that are not entry points (fn == nullptr). Before,
// every site-cache miss ran the full lower_bound (2.4% of the game thread).
struct NwIndEntry { uint32_t pc; bool returns_to_lr; void (*fn)(CPUContext&); };
static NwIndEntry s_nw_ind_cache[16384];
static inline NwIndEntry nw_ind_lookup(uint32_t target) {
    NwIndEntry& e = s_nw_ind_cache[(target >> 2) & 16383];
    if (e.pc == target) return e;
    const auto* end = dispatch_table + sizeof(dispatch_table) / sizeof(dispatch_table[0]);
    const auto* d = std::lower_bound(dispatch_table, end, target,
        [](const DispatchEntry& entry, uint32_t address) { return entry.address < address; });
    if (d != end && d->address == target && d->function)
        e = {target, d->returns_to_lr, d->function};
    else
        e = {target, false, nullptr};
    return e;
}
static inline uint32_t nw_ind_translate(uint32_t target) {
    if ((target & 0xF0000000) == 0xC0000000) return (target & 0x0FFFFFFF) | 0x80000000;
    if ((target & 0xF0000000) == 0xD0000000) return (target & 0x0FFFFFFF) | 0x90000000;
    if (target < 0x80000000) return target | 0x80000000;
    return target;
}
extern "C" bool nw_call_indirect(CPUContext& ctx) {
    const uint32_t target = nw_ind_translate(ctx.pc);
    // Copied out (by value): a nested call can refill the slot.
    const NwIndEntry e = nw_ind_lookup(target);
    if (!e.fn) return false;
    ctx.pc = target;
    e.fn(ctx);
    if (e.returns_to_lr) ctx.pc = ctx.lr;
    return true;
}

// indirect_ic: the slow path of a call site's inline cache (see
// nWiiRecomp/tools/indirect_ic.py): look the target up as nw_call_indirect
// does, remember it in the site's entry when no address translation was
// needed, and call it.
extern "C" bool nw_call_indirect_fill(CPUContext& ctx, NwIcSite* site) {
    const uint32_t raw = ctx.pc;
    const uint32_t target = nw_ind_translate(raw);
    const NwIndEntry e = nw_ind_lookup(target);
    if (!e.fn) return false;
    if (raw == target) {
        site->fn = e.fn;
        site->returns_to_lr = e.returns_to_lr;
        site->pc = raw;
    }
    ctx.pc = target;
    e.fn(ctx);
    if (e.returns_to_lr) ctx.pc = ctx.lr;
    return true;
}
'''


def process(path):
    src = path.read_text(encoding="utf-8")
    if MARK in src or "nw_call_indirect(ctx)" not in src:
        return 0
    n = src.count("nw_call_indirect(ctx)")
    out = src.replace("nw_call_indirect(ctx)", "NW_CALL_IND(ctx)")
    m = FUNC_RE.search(out)
    out = MARK + out[:m.start()] + DECL + out[m.start():]
    path.write_text(out, encoding="utf-8")
    return n


def main():
    root = Path(sys.argv[1])
    main_out = root / "main_output.cpp"
    text = main_out.read_text(encoding="utf-8")
    if "nw_ind_lookup" not in text:
        # nw_call_indirect (emitted by the recompiler) and its fill helper
        # are replaced by HELPER, which shares one lookup cache.
        anchor = 'extern "C" bool nw_call_indirect(CPUContext& ctx) {'
        i = text.index(anchor)
        if "struct NwIcSite" not in text[:i]:
            text = text[:i] + DECL + text[i:]
            i = text.index(anchor)
        fill = text.find('extern "C" bool nw_call_indirect_fill(CPUContext& ctx, NwIcSite* site) {', i)
        j = re.compile(r"\r?\n}\r?\n").search(text, fill if fill >= 0 else i).end()
        nl = "\r\n" if "\r\n" in text[i:j] else "\n"
        text = text[:i] + HELPER.lstrip("\n").replace("\n", nl) + text[j:]
        main_out.write_text(text, encoding="utf-8")
    total = sum(process(f) for f in sorted(root.glob("output_*.cpp")))
    print(f"indirect_ic: {total} indirect call sites with an inline cache")


if __name__ == "__main__":
    main()
