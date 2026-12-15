#!/usr/bin/env python3
"""Keep guest registers in C++ locals inside each recompiled function.

The recompiler emits every register access as a field of ctx (ctx.gpr[N],
ctx.fpr[N], ctx.ps1[N], ctx.cr[N].lt ...). Guest RAM is written through
uint8_t pointers, which may alias anything, so after every guest store the
compiler must reload every register it uses from memory: the generated code
spends much of its time re-reading registers.

This pass rewrites each `void name(CPUContext& ctx) {` function so that:
  - the registers it uses live in locals (gN, fN, qN, cN_lt...), loaded once
    at entry;
  - paired-single helpers (ctx.ps_add, ctx.psq_load, ...) become local
    versions working on those locals;
  - every call that receives ctx (other guest functions, HLE natives,
    process_pending_callbacks, micro_interpret...) is wrapped so the locals
    the function writes are stored to ctx before it and all locals are
    reloaded after it (the callee may read or change any register, switch
    threads, or longjmp away);
  - every return stores the written locals back.
lmw/stmw loops are unrolled first. A register file indexed with a
non-constant anywhere in a function stays in ctx for that function.

Usage: gpr_locals.py <export dir>   (rewrites output_*.cpp in place, once:
files already processed are skipped).
"""
import re
import sys
from pathlib import Path

MARK = "// gpr_locals: processed\n"
# FP/CR locals in every function (with the backward-branch poll skip the
# spills around calls cost more than they save: PC booted ~35% slower), so
# only leaf functions; GPR_LOCALS_ALL=1 enables them everywhere.
ALL_FILES_EVERYWHERE = __import__("os").environ.get("GPR_LOCALS_ALL") is not None
# Register files kept in locals in every function, leaf or not (comma list,
# e.g. GPR_LOCALS_FILES=cr). Default: CR too.
EVERYWHERE = set(filter(None, __import__("os").environ.get("GPR_LOCALS_FILES", "cr").split(",")))

FUNC_RE = re.compile(r"^(?:static )?void [A-Za-z_]\w*\(CPUContext& ctx\) \{$")

# Register files: name -> (pattern of a constant access, local name, C type,
# pattern of any access).
FILES = {
    "gpr": (re.compile(r"ctx\.gpr\[(\d+)\]"), "g{0}", "uint32_t", re.compile(r"ctx\.gpr\b")),
    "fpr": (re.compile(r"ctx\.fpr\[(\d+)\]"), "f{0}", "double", re.compile(r"ctx\.fpr\b")),
    "ps1": (re.compile(r"ctx\.ps1\[(\d+)\]"), "q{0}", "double", re.compile(r"ctx\.ps1\b")),
    "cr": (re.compile(r"ctx\.cr\[(\d+)\]\.(lt|gt|eq|so)\b"), "c{0}_{1}", "bool",
           re.compile(r"ctx\.cr\b")),
    # The count register (loop counters, indirect call targets).
    "ctr": (re.compile(r"ctx\.ctr\b()"), "cctr", "uint32_t", re.compile(r"ctx\.ctr\b")),
}

# Paired-single helpers rewritten onto locals: name -> (operand count after
# D, body using d0/d1 outputs and a{i}0/a{i}1 inputs).
PS_OPS = {
    "ps_add": (2, "r0 = a00 + a10; r1 = a01 + a11;"),
    "ps_sub": (2, "r0 = a00 - a10; r1 = a01 - a11;"),
    "ps_mul": (2, "r0 = a00 * a10; r1 = a01 * a11;"),
    "ps_madd": (3, "r0 = std::fma(a00, a10, a20); r1 = std::fma(a01, a11, a21);"),
    "ps_msub": (3, "r0 = std::fma(a00, a10, -a20); r1 = std::fma(a01, a11, -a21);"),
    "ps_nmadd": (3, "r0 = -std::fma(a00, a10, a20); r1 = -std::fma(a01, a11, a21);"),
    "ps_nmsub": (3, "r0 = -std::fma(a00, a10, -a20); r1 = -std::fma(a01, a11, -a21);"),
    "ps_mr": (1, "r0 = a00; r1 = a01;"),
    "ps_neg": (1, "r0 = -a00; r1 = -a01;"),
    "ps_abs": (1, "r0 = std::fabs(a00); r1 = std::fabs(a01);"),
    "ps_nabs": (1, "r0 = -std::fabs(a00); r1 = -std::fabs(a01);"),
    "ps_div": (2, "r0 = a00 / a10; r1 = a01 / a11;"),
    "ps_muls0": (2, "r0 = a00 * a10; r1 = a01 * a10;"),
    "ps_muls1": (2, "r0 = a00 * a11; r1 = a01 * a11;"),
    "ps_madds0": (3, "r0 = std::fma(a00, a10, a20); r1 = std::fma(a01, a10, a21);"),
    "ps_madds1": (3, "r0 = std::fma(a00, a11, a20); r1 = std::fma(a01, a11, a21);"),
    "ps_sum0": (3, "r0 = (double)(float)(a00 + a21); r1 = (double)(float)a11;"),
    "ps_sum1": (3, "r0 = (double)(float)a10; r1 = (double)(float)(a00 + a21);"),
    "ps_sel": (3, "r0 = (a00 >= 0.0) ? a10 : a20; r1 = (a01 >= 0.0) ? a11 : a21;"),
    "ps_merge00": (2, "r0 = a00; r1 = a10;"),
    "ps_merge01": (2, "r0 = a00; r1 = a11;"),
    "ps_merge10": (2, "r0 = a01; r1 = a10;"),
    "ps_merge11": (2, "r0 = a01; r1 = a11;"),
}
# Paired-single compares (crD, A, B) on lane 0 or lane 1.
PS_CMP = {"ps_cmpu0": "fpr", "ps_cmpo0": "fpr", "ps_cmpu1": "ps1", "ps_cmpo1": "ps1"}

# Compiler register save/restore helpers in main.dol (_savegpr_N, _restgpr_N,
# _savefpr_N, _restfpr_N): entry N stores/loads registers N..31 at
# r11 - (32-i)*size. Inlined, the functions calling them can become leaves.
REG_HELPERS = [
    (0x80020974, "fpr", "save"), (0x800209C0, "fpr", "rest"),
    (0x80020A0C, "gpr", "save"), (0x80020A58, "gpr", "rest"),
]
HELPER_CALL_RE = re.compile(
    r"ctx\.pc = (0x[0-9A-Fa-f]+); \w+\(ctx\);\n(\s*)if \(ctx\.pc != 0x[0-9A-Fa-f]+\) return;")

STMW_RE = re.compile(
    r"\{\n(\s*)uint32_t addr = ([^;]+);\n\s*for \(int i = (\d+); i <= 31; \+\+i\) \{\n"
    r"\s*ctx\.mmu\.write32\(addr, ctx\.gpr\[i\]\);\n\s*addr \+= 4;\n\s*\}\n(\s*)\}")
LMW_RE = re.compile(
    r"\{\n(\s*)uint32_t addr = ([^;]+);\n\s*for \(int i = (\d+); i <= 31; \+\+i\) \{\n"
    r"\s*ctx\.gpr\[i\] = ctx\.mmu\.read32\(addr\);\n\s*addr \+= 4;\n\s*\}\n(\s*)\}")
PPC_RE = re.compile(r"if \(process_pending_callbacks\(ctx\)\) return;")
# A call that hands ctx over: name(ctx) or name(ctx, ...), not ctx.member().
CALL_RE = re.compile(r"\b((?:[A-Za-z_]\w*::)*[A-Za-z_]\w*)\((ctx(?:,[^;()]*)?)\)")
# Member helpers that read or write registers by index and were not inlined.
MEMBER_RE = re.compile(r"\bctx\.(ps_\w+|psq_\w+)\(([^;()]*)\)")
PS_CALL_RE = re.compile(r"\bctx\.(ps_\w+)\(\s*(\d+)((?:\s*,\s*\d+)*)\s*\)")
PSQ_LOAD_RE = re.compile(r"\bctx\.psq_load\(\s*(\d+)\s*,([^;]*)\);")
PSQ_STORE_RE = re.compile(r"\bctx\.psq_store\(\s*(\d+)\s*,([^;]*)\);")

PRELUDE = r'''
// Guest memory with the address-space base held in a local (nwb): RAM is
// base + physical address, the hardware-register window and address 0xC
// go through the MMU's slow path.
#if defined(_MSC_VER) && !defined(__clang__)
#define NW_LIKELY(x) (x)
#else
#define NW_LIKELY(x) __builtin_expect(!!(x), 1)
#endif
static inline bool nw_fast(uint32_t p) {
    uint32_t hi = p >> 25;
#if defined(__clang__) || defined(__GNUC__)
    __asm__("" : "+r"(hi)); // keep the shift: folded back it costs a mov + and
#endif
    return NW_LIKELY((hi != 6u) & (p != 0xCu));
}
#define NW_RD(T, N, SW) \
static inline T nw_rd##N(CPUContext& c, uint8_t* b, uint32_t a) { \
    const uint32_t p = a & 0x3FFFFFFFu; \
    if (nw_fast(p)) { T v; std::memcpy(&v, b + p, sizeof(T)); return SW(v); } \
    return c.mmu.read##N##_slow(a); }
#define NW_WR(T, N, SW) \
static inline void nw_wr##N(CPUContext& c, uint8_t* b, uint32_t a, T v) { \
    const uint32_t p = a & 0x3FFFFFFFu; \
    if ((kNoWatch || !g_watch_addr) && nw_fast(p)) { const T s = SW(v); std::memcpy(b + p, &s, sizeof(T)); return; } \
    c.mmu.write##N##_slow(a, v); }
#define NW_ID(x) (x)
NW_RD(uint8_t, 8, NW_ID)
NW_RD(uint16_t, 16, __builtin_bswap16)
NW_RD(uint32_t, 32, __builtin_bswap32)
NW_RD(uint64_t, 64, __builtin_bswap64)
NW_WR(uint8_t, 8, NW_ID)
NW_WR(uint16_t, 16, __builtin_bswap16)
NW_WR(uint32_t, 32, __builtin_bswap32)
NW_WR(uint64_t, 64, __builtin_bswap64)
static inline float nw_rdf32(CPUContext& c, uint8_t* b, uint32_t a) {
    const uint32_t v = nw_rd32(c, b, a); float f; std::memcpy(&f, &v, 4); return f; }
static inline double nw_rdf64(CPUContext& c, uint8_t* b, uint32_t a) {
    const uint64_t v = nw_rd64(c, b, a); double d; std::memcpy(&d, &v, 8); return d; }
static inline void nw_wrf32(CPUContext& c, uint8_t* b, uint32_t a, float f) {
    const uint32_t p = a & 0x3FFFFFFFu;
    if ((kNoWatch || !g_watch_addr) && nw_fast(p)) {
        uint32_t v; std::memcpy(&v, &f, 4); v = __builtin_bswap32(v); std::memcpy(b + p, &v, 4); return; }
    c.mmu.write_f32_slow(a, f); }
static inline void nw_wrf64(CPUContext& c, uint8_t* b, uint32_t a, double d) {
    const uint32_t p = a & 0x3FFFFFFFu;
    if ((kNoWatch || !g_watch_addr) && nw_fast(p)) {
        uint64_t v; std::memcpy(&v, &d, 8); v = __builtin_bswap64(v); std::memcpy(b + p, &v, 8); return; }
    c.mmu.write_f64_slow(a, d); }

// gpr_locals helpers: paired-single quantised load/store on locals.
NW_SLOWPATH static void nwpsq_load_slow(CPUContext& c, double& d0, double& d1, uint32_t addr,
                              uint32_t W, uint32_t I) {
    const uint32_t g = c.gqr[I];
    const uint32_t t = (g >> 16) & 0x7;
    const float s = c.psq_scale_table(true)[(g >> 24) & 0x3F];
    const uint32_t es = (t == 0) ? 4 : ((t == 4 || t == 6) ? 1 : 2);
    const double v0 = c.psq_load_element(t, s, addr);
    const double v1 = W == 0 ? c.psq_load_element(t, s, addr + es) : 1.0;
    d0 = v0;
    d1 = v1;
}
NW_SLOWPATH static void nwpsq_store_slow(CPUContext& c, double s0, double s1, uint32_t addr,
                               uint32_t W, uint32_t I) {
    const uint32_t g = c.gqr[I];
    const uint32_t t = g & 0x7;
    const float s = c.psq_scale_table(false)[(g >> 8) & 0x3F];
    const uint32_t es = (t == 0) ? 4 : ((t == 4 || t == 6) ? 1 : 2);
    c.psq_store_element(t, s, addr, s0);
    if (W == 0) c.psq_store_element(t, s, addr + es, s1);
}


// Plain floats (quantisation type 0, GQR0 always) skip the scaled path.
static inline void nwpsq_load(CPUContext& c, double& d0, double& d1, uint32_t addr,
                              uint32_t W, uint32_t I) {
    if (NW_LIKELY(((c.gqr[I] >> 16) & 0x7) == 0)) {
        uint8_t* const b = c.mmu.base_;
        const double v0 = nw_rdf32(c, b, addr);
        const double v1 = W == 0 ? (double)nw_rdf32(c, b, addr + 4) : 1.0;
        d0 = v0;
        d1 = v1;
        return;
    }
    nwpsq_load_slow(c, d0, d1, addr, W, I);
}
static inline void nwpsq_store(CPUContext& c, double s0, double s1, uint32_t addr,
                               uint32_t W, uint32_t I) {
    if (NW_LIKELY((c.gqr[I] & 0x7) == 0)) {
        uint8_t* const b = c.mmu.base_;
        nw_wrf32(c, b, addr, (float)s0);
        if (W == 0) nw_wrf32(c, b, addr + 4, (float)s1);
        return;
    }
    nwpsq_store_slow(c, s0, s1, addr, W, I);
}
'''

# ctx.mmu accessors rewritten to the local-base helpers above.
MMU_CALLS = {
    "read8": "nw_rd8", "read16": "nw_rd16", "read32": "nw_rd32", "read64": "nw_rd64",
    "write8": "nw_wr8", "write16": "nw_wr16", "write32": "nw_wr32", "write64": "nw_wr64",
    "read_f32": "nw_rdf32", "read_f64": "nw_rdf64", "write_f32": "nw_wrf32",
    "write_f64": "nw_wrf64",
}
MMU_RE = re.compile(r"\bctx\.mmu\.(" + "|".join(MMU_CALLS) + r")\(")


def unroll(text):
    def stmw(m):
        ind, base, first = m.group(1), m.group(2), int(m.group(3))
        lines = [f"{ind}uint32_t addr = {base};"]
        for i in range(first, 32):
            lines.append(f"{ind}ctx.mmu.write32(addr + {4 * (i - first)}, ctx.gpr[{i}]);")
        return "{\n" + "\n".join(lines) + "\n" + m.group(4) + "}"

    def lmw(m):
        ind, base, first = m.group(1), m.group(2), int(m.group(3))
        lines = [f"{ind}uint32_t addr = {base};"]
        for i in range(first, 32):
            lines.append(f"{ind}ctx.gpr[{i}] = ctx.mmu.read32(addr + {4 * (i - first)});")
        return "{\n" + "\n".join(lines) + "\n" + m.group(4) + "}"

    return LMW_RE.sub(lmw, STMW_RE.sub(stmw, text))


def inline_ps(body):
    """Rewrite ps_* / psq_* helpers with constant register operands."""
    def ps(m):
        name, d = m.group(1), m.group(2)
        ops = [x.strip() for x in m.group(3).split(",") if x.strip()]
        if name not in PS_OPS or len(ops) != PS_OPS[name][0]:
            return m.group(0)
        code = PS_OPS[name][1]
        for i, r in enumerate(ops):
            code = code.replace(f"a{i}0", f"ctx.fpr[{r}]").replace(f"a{i}1", f"ctx.ps1[{r}]")
        # Compute both lanes before writing: D may alias a source.
        code = code.replace("r0 =", "const double r0 =").replace("r1 =", "const double r1 =")
        return f"{{ {code} ctx.fpr[{d}] = r0; ctx.ps1[{d}] = r1; }}"

    def cmp(m):
        name, d = m.group(1), m.group(2)
        ops = [x.strip() for x in m.group(3).split(",") if x.strip()]
        if name not in PS_CMP or len(ops) != 2:
            return m.group(0)
        lane = PS_CMP[name]
        return (f"{{ const double x = ctx.{lane}[{ops[0]}], y = ctx.{lane}[{ops[1]}]; "
                f"const bool un = std::isnan(x) || std::isnan(y); "
                f"ctx.cr[{d}].lt = !un && x < y; ctx.cr[{d}].gt = !un && x > y; "
                f"ctx.cr[{d}].eq = !un && x == y; ctx.cr[{d}].so = un; }}")

    body = PS_CALL_RE.sub(cmp, body)
    body = PS_CALL_RE.sub(ps, body)
    body = PSQ_LOAD_RE.sub(lambda m: f"nwpsq_load(ctx, ctx.fpr[{m.group(1)}], ctx.ps1[{m.group(1)}],{m.group(2)});", body)
    body = PSQ_STORE_RE.sub(lambda m: f"nwpsq_store(ctx, ctx.fpr[{m.group(1)}], ctx.ps1[{m.group(1)}],{m.group(2)});", body)
    return body


def inline_reg_helpers(body):
    def sub(m):
        t = int(m.group(1), 16)
        ind = m.group(2)
        for base, kind, op in REG_HELPERS:
            if base <= t < base + 72 and (t - base) % 4 == 0:
                first = 14 + (t - base) // 4
                size = 8 if kind == "fpr" else 4
                out = []
                for i in range(first, 32):
                    ea = f"ctx.gpr[11] + {-(32 - i) * size}"
                    if kind == "gpr" and op == "save":
                        out.append(f"ctx.mmu.write32({ea}, ctx.gpr[{i}]);")
                    elif kind == "gpr":
                        out.append(f"ctx.gpr[{i}] = ctx.mmu.read32({ea});")
                    elif op == "save":
                        out.append(f"ctx.mmu.write_f64({ea}, ctx.fpr[{i}]);")
                    else:
                        out.append(f"ctx.fpr[{i}] = ctx.mmu.read_f64({ea});")
                return f"// inlined {op}{kind}_{first}\n{ind}" + f"\n{ind}".join(out)
        return m.group(0)

    return HELPER_CALL_RE.sub(sub, body)


def transform_function(lines):
    body = "".join(lines[1:-1])
    # Per-iteration statistics counter in every loop: a load and a store of
    # ctx for nothing but the heartbeat log.
    body = body.replace("++ctx.inst_count; // loop iterations, for stats\n", "")
    body = unroll(body)
    body = inline_reg_helpers(body)
    body = inline_ps(body)

    # Which register files can live in locals here. Floating-point and CR
    # registers only in leaf functions: around a call every local has to be
    # stored and reloaded, and with up to 32+32+32 FP/CR values that cost
    # more than the reloads it saved (the game booted at half speed).
    def real_call(m):
        return m.group(1) not in ("nwpsq_load", "nwpsq_store") and             not m.group(1).endswith("reentry_miss")
    # Backward-branch polls do not count: they only store the locals (no
    # reload, see below) and run every 8th time.
    def real_call2(m):
        return real_call(m) and m.group(1) != "process_pending_callbacks"
    is_leaf = not (any(real_call2(m) for m in CALL_RE.finditer(body))
                   or MEMBER_RE.search(body))
    locals_ = []  # (key, local name, C type, ctx expression)
    for fname, (pat, lname, ctype, anypat) in FILES.items():
        if fname not in ("gpr", "ctr") and fname not in EVERYWHERE and not is_leaf and not ALL_FILES_EVERYWHERE:
            continue
        if anypat.search(pat.sub("", body)):
            continue  # variable index or whole-array use: keep in ctx
        seen = []
        for m in pat.finditer(body):
            g = m.groups()
            if g not in seen:
                seen.append(g)
        for g in seen:
            expr = "ctx.ctr" if fname == "ctr" else (
                f"ctx.{fname}[{g[0]}]" + (f".{g[1]}" if len(g) > 1 else ""))
            locals_.append((g, lname.format(*g), ctype, expr))
        body = pat.sub(lambda m, ln=lname: ln.format(*m.groups()), body)
    if not locals_:
        return None

    names = [l[1] for l in locals_]
    name_set = set(names)
    written = set()
    for m in re.finditer(r"\b([gfqc]\w*?)\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)", body):
        if m.group(1) in name_set:
            written.add(m.group(1))
    for m in re.finditer(r"nwpsq_load\(ctx, (\w+), (\w+),", body):
        written.update({m.group(1), m.group(2)})
    if "cctr" in name_set and re.search(r"\bcctr\s*(?:--|\+\+)|(?:--|\+\+)\s*cctr\b", body):
        written.add("cctr")

    flush = "(" + ", ".join([f"{e} = {n}" for (_, n, _, e) in locals_ if n in written] + ["0"]) + ")"
    reload = "(" + ", ".join([f"{n} = {e}" for (_, n, _, e) in locals_] + ["0"]) + ")"

    # Backward-branch poll: skip the call while the runtime says nothing is
    # pending (g_ppc_skip), so loops do not spill and reload every local.
    # When it returns false no register changed (interrupts and callbacks
    # leave through longjmp or a true return), so nothing is reloaded; on
    # true ctx holds another context and the locals must not be stored.
    body = PPC_RE.sub("{ if (g_ppc_skip) --g_ppc_skip; else if ((NW_F, "
                      "process_pending_callbacks(ctx))) __nw_raw_return__; }",
                      body)

    def wrap_call(m):
        name = m.group(1)
        if name in ("process_pending_callbacks", "nwpsq_load", "nwpsq_store"):
            return m.group(0)
        return f"(NW_F, {name}({m.group(2)}), NW_R)"

    body = CALL_RE.sub(wrap_call, body)
    # Register-indexed helpers left in ctx form read and write ctx directly.
    body = MEMBER_RE.sub(lambda m: f"(NW_F, ctx.{m.group(1)}({m.group(2)}), NW_R)", body)
    # Guest memory through the local base pointer (after the call wrapping,
    # so these helpers are not mistaken for calls that need spills).
    body = MMU_RE.sub(lambda m: MMU_CALLS[m.group(1)] + "(ctx, nwb, ", body)
    body = re.sub(r"(?<![\w)])return;", "{ (void)NW_F; return; }", body)
    body = body.replace("(void)NW_F; { (void)NW_F; return; }", "(void)NW_F; return;")
    body = body.replace("__nw_raw_return__;", "return;")

    by_type = {}
    for (_, n, t, e) in locals_:
        by_type.setdefault(t, []).append(f"{n} = {e}")
    decl = "".join(f"    {t} " + ", ".join(v) + ";\n" for t, v in by_type.items())
    decl += ("    uint8_t* const nwb = ctx.mmu.base_; (void)nwb;\n"
             "    bool nw_pp = false; (void)nw_pp;\n"
             f"#define NW_F {flush}\n#define NW_R {reload}\n")
    tail = "    (void)NW_F;\n#undef NW_F\n#undef NW_R\n" + lines[-1]
    return lines[0] + decl + body + tail


def process(path):
    src = path.read_text(encoding="utf-8")
    if src.startswith(MARK):
        return 0, 0
    out, i, n_done, n_skip = [], 0, 0, 0
    lines = src.splitlines(keepends=True)
    prelude_done = False
    while i < len(lines):
        if FUNC_RE.match(lines[i].rstrip("\n")):
            if not prelude_done:
                out.append(PRELUDE)
                prelude_done = True
            j = i + 1
            while j < len(lines) and lines[j].rstrip("\n") != "}":
                j += 1
            fn = lines[i:j + 1]
            new = transform_function(fn)
            if new is None:
                out.extend(fn)
                n_skip += 1
            else:
                out.append(new)
                n_done += 1
            i = j + 1
        else:
            out.append(lines[i])
            i += 1
    path.write_text(MARK + "".join(out), encoding="utf-8")
    return n_done, n_skip


def main():
    root = Path(sys.argv[1])
    total_d = total_s = 0
    for f in sorted(root.glob("output_*.cpp")):
        d, s = process(f)
        total_d += d
        total_s += s
    print(f"gpr_locals: {total_d} functions rewritten, {total_s} left as is")


if __name__ == "__main__":
    main()
