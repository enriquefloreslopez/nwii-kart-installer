#!/usr/bin/env python3
"""Cheaper function entry in the generated code.

- The re-entry switch (resuming in the middle of a function) was merged by
  the compiler with the `ctx.pc != entry` test into one binary search, so a
  normal call walked three or four compares before reaching its first
  instruction. The test is now marked unlikely, so the entry comes first.
- The per-call trace hook (NWII_TRACE_CALLS) loads a global through the GOT
  on every call. It is compiled only where NW_TRACE_CALLS is set; Android
  builds leave it out.
- Loads and stores relative to r1 (stack), r2 and r13 (small-data bases)
  always hit RAM, never the hardware registers: they skip the MMIO test
  (8 ARM instructions per access down to 3).

Usage: entry_fast.py <export dir>
"""
import re
import sys
from pathlib import Path

MARK = "// entry_fast: processed\n"
SWITCH_RE = re.compile(r"^    if \(ctx\.pc != (0x[0-9A-F]+)\) \{\n        switch \(ctx\.pc\) \{", re.M)
TRACE_RE = re.compile(r"^    if \(nwii::runtime::g_trace_calls && ctx\.pc == (0x[0-9A-F]+)\) "
                      r"nwii::runtime::trace_call\(\1, ctx\);\n", re.M)
RAM_RE = re.compile(r"\bnw_(rd|wr)(8|16|32|64|f32|f64)\(ctx, nwb, (g1|g2|g13)\b(?! *[*&|^<>])")
RAM_ANCHOR = "    c.mmu.write_f64_slow(a, d); }\n"
RAM_HELPERS = """// Accesses through r1/r2/r13 (stack and small-data areas): always RAM.
#define NW_RDR(T, N, SW) \\
static inline T nw_rd##N##_ram(CPUContext&, uint8_t* b, uint32_t a) { \\
    T v; std::memcpy(&v, b + (a & 0x3FFFFFFFu), sizeof(T)); return SW(v); }
#define NW_WRR(T, N, SW) \\
static inline void nw_wr##N##_ram(CPUContext& c, uint8_t* b, uint32_t a, T v) { \\
    if (!kNoWatch && g_watch_addr) { c.mmu.write##N##_slow(a, v); return; } \\
    const T s = SW(v); std::memcpy(b + (a & 0x3FFFFFFFu), &s, sizeof(T)); }
NW_RDR(uint8_t, 8, NW_ID)
NW_RDR(uint16_t, 16, __builtin_bswap16)
NW_RDR(uint32_t, 32, __builtin_bswap32)
NW_RDR(uint64_t, 64, __builtin_bswap64)
NW_WRR(uint8_t, 8, NW_ID)
NW_WRR(uint16_t, 16, __builtin_bswap16)
NW_WRR(uint32_t, 32, __builtin_bswap32)
NW_WRR(uint64_t, 64, __builtin_bswap64)
static inline float nw_rdf32_ram(CPUContext& c, uint8_t* b, uint32_t a) {
    const uint32_t v = nw_rd32_ram(c, b, a); float f; std::memcpy(&f, &v, 4); return f; }
static inline double nw_rdf64_ram(CPUContext& c, uint8_t* b, uint32_t a) {
    const uint64_t v = nw_rd64_ram(c, b, a); double d; std::memcpy(&d, &v, 8); return d; }
static inline void nw_wrf32_ram(CPUContext& c, uint8_t* b, uint32_t a, float f) {
    uint32_t v; std::memcpy(&v, &f, 4); nw_wr32_ram(c, b, a, v); }
static inline void nw_wrf64_ram(CPUContext& c, uint8_t* b, uint32_t a, double d) {
    uint64_t v; std::memcpy(&v, &d, 8); nw_wr64_ram(c, b, a, v); }
"""

PRELUDE = """#ifndef NW_TRACE_CALLS
#if defined(__ANDROID__)
#define NW_TRACE_CALLS 0
#else
#define NW_TRACE_CALLS 1
#endif
#endif
"""


def main():
    export = Path(sys.argv[1])
    n_sw = n_tr = n_ram = 0
    for path in sorted(export.glob("output_*.cpp")):
        text = path.read_text(encoding="utf-8")
        if MARK in text:
            continue
        text, a = SWITCH_RE.subn(
            r"    if (!NW_LIKELY(ctx.pc == \1)) {\n        switch (ctx.pc) {", text)
        text, b = TRACE_RE.subn(
            r"#if NW_TRACE_CALLS\n    if (nwii::runtime::g_trace_calls && ctx.pc == \1) "
            r"nwii::runtime::trace_call(\1, ctx);\n#endif\n", text)
        n_sw += a
        n_tr += b
        if RAM_ANCHOR in text:
            text, c = RAM_RE.subn(lambda m: f"nw_{m.group(1)}{m.group(2)}_ram(ctx, nwb, {m.group(3)}", text)
            text = text.replace(RAM_ANCHOR, RAM_ANCHOR + RAM_HELPERS, 1)
            n_ram += c
        path.write_text(MARK + PRELUDE + text, encoding="utf-8")
    print(f"entry_fast: {n_sw} entry tests, {n_tr} trace hooks, {n_ram} stack/small-data accesses")


if __name__ == "__main__":
    main()
