// Generated from nWiiRecomp/tools/*.py by tools/gen_pp_strings.py: text the passes insert verbatim.
// Do not edit by hand; keep in sync with the Python reference.
#pragma once
static const char* const k_gpr_locals_MARK =
    "// gpr_locals: processed\n";
static const char* const k_gpr_locals_PRELUDE =
    "\n"
    "// Guest memory with the address-space base held in a local (nwb): RAM is\n"
    "// base + physical address, the hardware-register window and address 0xC\n"
    "// go through the MMU's slow path.\n"
    "#if defined(_MSC_VER) && !defined(__clang__)\n"
    "#define NW_LIKELY(x) (x)\n"
    "#else\n"
    "#define NW_LIKELY(x) __builtin_expect(!!(x), 1)\n"
    "#endif\n"
    "static inline bool nw_fast(uint32_t p) {\n"
    "    uint32_t hi = p >> 25;\n"
    "#if defined(__clang__) || defined(__GNUC__)\n"
    "    __asm__(\"\" : \"+r\"(hi)); // keep the shift: folded back it costs a mov + and\n"
    "#endif\n"
    "    return NW_LIKELY((hi != 6u) & (p != 0xCu));\n"
    "}\n"
    "#define NW_RD(T, N, SW) \\\n"
    "static inline T nw_rd##N(CPUContext& c, uint8_t* b, uint32_t a) { \\\n"
    "    const uint32_t p = a & 0x3FFFFFFFu; \\\n"
    "    if (nw_fast(p)) { T v; std::memcpy(&v, b + p, sizeof(T)); return SW(v); } \\\n"
    "    return c.mmu.read##N##_slow(a); }\n"
    "#define NW_WR(T, N, SW) \\\n"
    "static inline void nw_wr##N(CPUContext& c, uint8_t* b, uint32_t a, T v) { \\\n"
    "    const uint32_t p = a & 0x3FFFFFFFu; \\\n"
    "    if ((kNoWatch || !g_watch_addr) && nw_fast(p)) { const T s = SW(v); std::memcpy(b + p, &s, sizeof(T)); return; } \\\n"
    "    c.mmu.write##N##_slow(a, v); }\n"
    "#define NW_ID(x) (x)\n"
    "NW_RD(uint8_t, 8, NW_ID)\n"
    "NW_RD(uint16_t, 16, __builtin_bswap16)\n"
    "NW_RD(uint32_t, 32, __builtin_bswap32)\n"
    "NW_RD(uint64_t, 64, __builtin_bswap64)\n"
    "NW_WR(uint8_t, 8, NW_ID)\n"
    "NW_WR(uint16_t, 16, __builtin_bswap16)\n"
    "NW_WR(uint32_t, 32, __builtin_bswap32)\n"
    "NW_WR(uint64_t, 64, __builtin_bswap64)\n"
    "static inline float nw_rdf32(CPUContext& c, uint8_t* b, uint32_t a) {\n"
    "    const uint32_t v = nw_rd32(c, b, a); float f; std::memcpy(&f, &v, 4); return f; }\n"
    "static inline double nw_rdf64(CPUContext& c, uint8_t* b, uint32_t a) {\n"
    "    const uint64_t v = nw_rd64(c, b, a); double d; std::memcpy(&d, &v, 8); return d; }\n"
    "static inline void nw_wrf32(CPUContext& c, uint8_t* b, uint32_t a, float f) {\n"
    "    const uint32_t p = a & 0x3FFFFFFFu;\n"
    "    if ((kNoWatch || !g_watch_addr) && nw_fast(p)) {\n"
    "        uint32_t v; std::memcpy(&v, &f, 4); v = __builtin_bswap32(v); std::memcpy(b + p, &v, 4); return; }\n"
    "    c.mmu.write_f32_slow(a, f); }\n"
    "static inline void nw_wrf64(CPUContext& c, uint8_t* b, uint32_t a, double d) {\n"
    "    const uint32_t p = a & 0x3FFFFFFFu;\n"
    "    if ((kNoWatch || !g_watch_addr) && nw_fast(p)) {\n"
    "        uint64_t v; std::memcpy(&v, &d, 8); v = __builtin_bswap64(v); std::memcpy(b + p, &v, 8); return; }\n"
    "    c.mmu.write_f64_slow(a, d); }\n"
    "\n"
    "// gpr_locals helpers: paired-single quantised load/store on locals.\n"
    "NW_SLOWPATH static void nwpsq_load_slow(CPUContext& c, double& d0, double& d1, uint32_t addr,\n"
    "                              uint32_t W, uint32_t I) {\n"
    "    const uint32_t g = c.gqr[I];\n"
    "    const uint32_t t = (g >> 16) & 0x7;\n"
    "    const float s = c.psq_scale_table(true)[(g >> 24) & 0x3F];\n"
    "    const uint32_t es = (t == 0) ? 4 : ((t == 4 || t == 6) ? 1 : 2);\n"
    "    const double v0 = c.psq_load_element(t, s, addr);\n"
    "    const double v1 = W == 0 ? c.psq_load_element(t, s, addr + es) : 1.0;\n"
    "    d0 = v0;\n"
    "    d1 = v1;\n"
    "}\n"
    "NW_SLOWPATH static void nwpsq_store_slow(CPUContext& c, double s0, double s1, uint32_t addr,\n"
    "                               uint32_t W, uint32_t I) {\n"
    "    const uint32_t g = c.gqr[I];\n"
    "    const uint32_t t = g & 0x7;\n"
    "    const float s = c.psq_scale_table(false)[(g >> 8) & 0x3F];\n"
    "    const uint32_t es = (t == 0) ? 4 : ((t == 4 || t == 6) ? 1 : 2);\n"
    "    c.psq_store_element(t, s, addr, s0);\n"
    "    if (W == 0) c.psq_store_element(t, s, addr + es, s1);\n"
    "}\n"
    "\n"
    "\n"
    "// Plain floats (quantisation type 0, GQR0 always) skip the scaled path.\n"
    "static inline void nwpsq_load(CPUContext& c, double& d0, double& d1, uint32_t addr,\n"
    "                              uint32_t W, uint32_t I) {\n"
    "    if (NW_LIKELY(((c.gqr[I] >> 16) & 0x7) == 0)) {\n"
    "        uint8_t* const b = c.mmu.base_;\n"
    "        const double v0 = nw_rdf32(c, b, addr);\n"
    "        const double v1 = W == 0 ? (double)nw_rdf32(c, b, addr + 4) : 1.0;\n"
    "        d0 = v0;\n"
    "        d1 = v1;\n"
    "        return;\n"
    "    }\n"
    "    nwpsq_load_slow(c, d0, d1, addr, W, I);\n"
    "}\n"
    "static inline void nwpsq_store(CPUContext& c, double s0, double s1, uint32_t addr,\n"
    "                               uint32_t W, uint32_t I) {\n"
    "    if (NW_LIKELY((c.gqr[I] & 0x7) == 0)) {\n"
    "        uint8_t* const b = c.mmu.base_;\n"
    "        nw_wrf32(c, b, addr, (float)s0);\n"
    "        if (W == 0) nw_wrf32(c, b, addr + 4, (float)s1);\n"
    "        return;\n"
    "    }\n"
    "    nwpsq_store_slow(c, s0, s1, addr, W, I);\n"
    "}\n";
static const char* const k_indirect_calls_MARK =
    "// indirect_calls: processed\n";
static const char* const k_indirect_calls_DECL =
    "extern \"C\" bool nw_call_indirect(CPUContext& ctx);\n";
static const char* const k_indirect_calls_HELPER =
    "\n"
    "\n"
    "// indirect_calls: bctrl targets called from the call site (see\n"
    "// nWiiRecomp/tools/indirect_calls.py). Returns false when the target is not\n"
    "// an entry point; the caller then returns to the dispatcher as before.\n"
    "#if defined(__clang__)\n"
    "#pragma clang optimize on\n"
    "#endif\n"
    "extern \"C\" bool nw_call_indirect(CPUContext& ctx) {\n"
    "    uint32_t target = ctx.pc;\n"
    "    if ((target & 0xF0000000) == 0xC0000000) target = (target & 0x0FFFFFFF) | 0x80000000;\n"
    "    else if ((target & 0xF0000000) == 0xD0000000) target = (target & 0x0FFFFFFF) | 0x90000000;\n"
    "    else if (target < 0x80000000) target |= 0x80000000;\n"
    "    struct Entry { uint32_t pc; bool returns_to_lr; void (*fn)(CPUContext&); };\n"
    "    static Entry s_cache[16384];\n"
    "    Entry& e = s_cache[(target >> 2) & 16383];\n"
    "    if (e.pc != target || !e.fn) {\n"
    "        const auto* end = dispatch_table + sizeof(dispatch_table) / sizeof(dispatch_table[0]);\n"
    "        const auto* d = std::lower_bound(dispatch_table, end, target,\n"
    "            [](const DispatchEntry& entry, uint32_t address) { return entry.address < address; });\n"
    "        if (d == end || d->address != target) return false;\n"
    "        e = {target, d->returns_to_lr, d->function};\n"
    "    }\n"
    "    // Copied out first: a nested call can refill this slot.\n"
    "    void (*const fn)(CPUContext&) = e.fn;\n"
    "    const bool returns_to_lr = e.returns_to_lr;\n"
    "    ctx.pc = target;\n"
    "    fn(ctx);\n"
    "    if (returns_to_lr) ctx.pc = ctx.lr;\n"
    "    return true;\n"
    "}\n";
static const char* const k_abi_reload_MARK =
    "// abi_reload: processed\n";
static const char* const k_lazy_flush_MARK =
    "// lazy_flush: processed\n";
static const char* const k_entry_fast_MARK =
    "// entry_fast: processed\n";
static const char* const k_entry_fast_PRELUDE =
    "#ifndef NW_TRACE_CALLS\n"
    "#if defined(__ANDROID__)\n"
    "#define NW_TRACE_CALLS 0\n"
    "#else\n"
    "#define NW_TRACE_CALLS 1\n"
    "#endif\n"
    "#endif\n";
static const char* const k_entry_fast_RAM_ANCHOR =
    "    c.mmu.write_f64_slow(a, d); }\n";
static const char* const k_entry_fast_RAM_HELPERS =
    "// Accesses through r1/r2/r13 (stack and small-data areas): always RAM.\n"
    "#define NW_RDR(T, N, SW) \\\n"
    "static inline T nw_rd##N##_ram(CPUContext&, uint8_t* b, uint32_t a) { \\\n"
    "    T v; std::memcpy(&v, b + (a & 0x3FFFFFFFu), sizeof(T)); return SW(v); }\n"
    "#define NW_WRR(T, N, SW) \\\n"
    "static inline void nw_wr##N##_ram(CPUContext& c, uint8_t* b, uint32_t a, T v) { \\\n"
    "    if (!kNoWatch && g_watch_addr) { c.mmu.write##N##_slow(a, v); return; } \\\n"
    "    const T s = SW(v); std::memcpy(b + (a & 0x3FFFFFFFu), &s, sizeof(T)); }\n"
    "NW_RDR(uint8_t, 8, NW_ID)\n"
    "NW_RDR(uint16_t, 16, __builtin_bswap16)\n"
    "NW_RDR(uint32_t, 32, __builtin_bswap32)\n"
    "NW_RDR(uint64_t, 64, __builtin_bswap64)\n"
    "NW_WRR(uint8_t, 8, NW_ID)\n"
    "NW_WRR(uint16_t, 16, __builtin_bswap16)\n"
    "NW_WRR(uint32_t, 32, __builtin_bswap32)\n"
    "NW_WRR(uint64_t, 64, __builtin_bswap64)\n"
    "static inline float nw_rdf32_ram(CPUContext& c, uint8_t* b, uint32_t a) {\n"
    "    const uint32_t v = nw_rd32_ram(c, b, a); float f; std::memcpy(&f, &v, 4); return f; }\n"
    "static inline double nw_rdf64_ram(CPUContext& c, uint8_t* b, uint32_t a) {\n"
    "    const uint64_t v = nw_rd64_ram(c, b, a); double d; std::memcpy(&d, &v, 8); return d; }\n"
    "static inline void nw_wrf32_ram(CPUContext& c, uint8_t* b, uint32_t a, float f) {\n"
    "    uint32_t v; std::memcpy(&v, &f, 4); nw_wr32_ram(c, b, a, v); }\n"
    "static inline void nw_wrf64_ram(CPUContext& c, uint8_t* b, uint32_t a, double d) {\n"
    "    uint64_t v; std::memcpy(&v, &d, 8); nw_wr64_ram(c, b, a, v); }\n";
static const char* const k_frame_pacing_MARK =
    "// frame_pacing: processed\n";
static const char* const k_frame_pacing_DECL =
    "extern \"C\" bool nw_skip_frame_wait(CPUContext& ctx);\n";
static const char* const k_native_math_MARK =
    "// native_math: processed\n";
static const char* const k_tail_calls_MARK =
    "// tail_calls: processed\n";
static const char* const k_tail_calls_DECL =
    "extern \"C\" bool nw_call_indirect(CPUContext& ctx);\n"
    "extern \"C\" uint32_t nw_tail_depth;\n";
static const char* const k_indirect_ic_MARK =
    "// indirect_ic: processed\n";
static const char* const k_indirect_ic_DECL =
    "#ifndef NW_CALL_IND\n"
    "struct NwIcSite { uint32_t pc; bool returns_to_lr; void (*fn)(CPUContext&); };\n"
    "extern \"C\" bool nw_call_indirect_fill(CPUContext& ctx, NwIcSite* site);\n"
    "// pc starts odd: never a branch target, so the first call always fills.\n"
    "#define NW_CALL_IND(c) ([&]() -> bool { \\\n"
    "    static NwIcSite s_ic = {1, false, nullptr}; \\\n"
    "    if (NW_LIKELY((c).pc == s_ic.pc)) { \\\n"
    "        void (*const nw_f)(CPUContext&) = s_ic.fn; \\\n"
    "        const bool nw_l = s_ic.returns_to_lr; \\\n"
    "        nw_f(c); \\\n"
    "        if (nw_l) (c).pc = (c).lr; \\\n"
    "        return true; \\\n"
    "    } \\\n"
    "    return nw_call_indirect_fill((c), &s_ic); }())\n"
    "#endif\n";
static const char* const k_indirect_ic_HELPER =
    "\n"
    "// Shared target lookup of nw_call_indirect and the call-site caches: a\n"
    "// direct-mapped cache in front of the binary search of dispatch_table, which\n"
    "// also remembers targets that are not entry points (fn == nullptr). Before,\n"
    "// every site-cache miss ran the full lower_bound (2.4% of the game thread).\n"
    "struct NwIndEntry { uint32_t pc; bool returns_to_lr; void (*fn)(CPUContext&); };\n"
    "static NwIndEntry s_nw_ind_cache[16384];\n"
    "static inline NwIndEntry nw_ind_lookup(uint32_t target) {\n"
    "    NwIndEntry& e = s_nw_ind_cache[(target >> 2) & 16383];\n"
    "    if (e.pc == target) return e;\n"
    "    const auto* end = dispatch_table + sizeof(dispatch_table) / sizeof(dispatch_table[0]);\n"
    "    const auto* d = std::lower_bound(dispatch_table, end, target,\n"
    "        [](const DispatchEntry& entry, uint32_t address) { return entry.address < address; });\n"
    "    if (d != end && d->address == target && d->function)\n"
    "        e = {target, d->returns_to_lr, d->function};\n"
    "    else\n"
    "        e = {target, false, nullptr};\n"
    "    return e;\n"
    "}\n"
    "static inline uint32_t nw_ind_translate(uint32_t target) {\n"
    "    if ((target & 0xF0000000) == 0xC0000000) return (target & 0x0FFFFFFF) | 0x80000000;\n"
    "    if ((target & 0xF0000000) == 0xD0000000) return (target & 0x0FFFFFFF) | 0x90000000;\n"
    "    if (target < 0x80000000) return target | 0x80000000;\n"
    "    return target;\n"
    "}\n"
    "extern \"C\" bool nw_call_indirect(CPUContext& ctx) {\n"
    "    const uint32_t target = nw_ind_translate(ctx.pc);\n"
    "    // Copied out (by value): a nested call can refill the slot.\n"
    "    const NwIndEntry e = nw_ind_lookup(target);\n"
    "    if (!e.fn) return false;\n"
    "    ctx.pc = target;\n"
    "    e.fn(ctx);\n"
    "    if (e.returns_to_lr) ctx.pc = ctx.lr;\n"
    "    return true;\n"
    "}\n"
    "\n"
    "// indirect_ic: the slow path of a call site's inline cache (see\n"
    "// nWiiRecomp/tools/indirect_ic.py): look the target up as nw_call_indirect\n"
    "// does, remember it in the site's entry when no address translation was\n"
    "// needed, and call it.\n"
    "extern \"C\" bool nw_call_indirect_fill(CPUContext& ctx, NwIcSite* site) {\n"
    "    const uint32_t raw = ctx.pc;\n"
    "    const uint32_t target = nw_ind_translate(raw);\n"
    "    const NwIndEntry e = nw_ind_lookup(target);\n"
    "    if (!e.fn) return false;\n"
    "    if (raw == target) {\n"
    "        site->fn = e.fn;\n"
    "        site->returns_to_lr = e.returns_to_lr;\n"
    "        site->pc = raw;\n"
    "    }\n"
    "    ctx.pc = target;\n"
    "    e.fn(ctx);\n"
    "    if (e.returns_to_lr) ctx.pc = ctx.lr;\n"
    "    return true;\n"
    "}\n";
struct PsOp { const char* name; int nops; const char* code; };
static const PsOp k_ps_ops[] = {
    {"ps_add", 2, "r0 = a00 + a10; r1 = a01 + a11;"},
    {"ps_sub", 2, "r0 = a00 - a10; r1 = a01 - a11;"},
    {"ps_mul", 2, "r0 = a00 * a10; r1 = a01 * a11;"},
    {"ps_madd", 3, "r0 = std::fma(a00, a10, a20); r1 = std::fma(a01, a11, a21);"},
    {"ps_msub", 3, "r0 = std::fma(a00, a10, -a20); r1 = std::fma(a01, a11, -a21);"},
    {"ps_nmadd", 3, "r0 = -std::fma(a00, a10, a20); r1 = -std::fma(a01, a11, a21);"},
    {"ps_nmsub", 3, "r0 = -std::fma(a00, a10, -a20); r1 = -std::fma(a01, a11, -a21);"},
    {"ps_mr", 1, "r0 = a00; r1 = a01;"},
    {"ps_neg", 1, "r0 = -a00; r1 = -a01;"},
    {"ps_abs", 1, "r0 = std::fabs(a00); r1 = std::fabs(a01);"},
    {"ps_nabs", 1, "r0 = -std::fabs(a00); r1 = -std::fabs(a01);"},
    {"ps_div", 2, "r0 = a00 / a10; r1 = a01 / a11;"},
    {"ps_muls0", 2, "r0 = a00 * a10; r1 = a01 * a10;"},
    {"ps_muls1", 2, "r0 = a00 * a11; r1 = a01 * a11;"},
    {"ps_madds0", 3, "r0 = std::fma(a00, a10, a20); r1 = std::fma(a01, a10, a21);"},
    {"ps_madds1", 3, "r0 = std::fma(a00, a11, a20); r1 = std::fma(a01, a11, a21);"},
    {"ps_sum0", 3, "r0 = (double)(float)(a00 + a21); r1 = (double)(float)a11;"},
    {"ps_sum1", 3, "r0 = (double)(float)a10; r1 = (double)(float)(a00 + a21);"},
    {"ps_sel", 3, "r0 = (a00 >= 0.0) ? a10 : a20; r1 = (a01 >= 0.0) ? a11 : a21;"},
    {"ps_merge00", 2, "r0 = a00; r1 = a10;"},
    {"ps_merge01", 2, "r0 = a00; r1 = a11;"},
    {"ps_merge10", 2, "r0 = a01; r1 = a10;"},
    {"ps_merge11", 2, "r0 = a01; r1 = a11;"},
};
