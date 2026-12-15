// C++ port of nWiiRecomp/tools/{indirect_calls,abi_reload,entry_fast,
// frame_pacing,native_math,tail_calls,indirect_ic}.py.
#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include "pp_passes.h"
#include "nwii/sha256.h"
#include "pp_util.h"

namespace nwii::pp {
namespace {
#include "pp_strings.inc"

// Line starts of `^(?:static )?void NAME\(CPUContext& ctx\) \{` + `$` or "\n".
struct FuncHdr {
    size_t start, end;  // end: after "{" ("$" form) or after "{\n"
    sv name;
};
std::vector<FuncHdr> func_headers(sv s, bool allow_static, bool strict, bool need_nl) {
    std::vector<FuncHdr> v;
    size_t p = 0;
    while (p < s.size()) {
        if (s[p] == 'v' || (allow_static && s[p] == 's')) {
            sv name;
            const size_t e = func_header(s, p, allow_static, strict, &name);
            if (e != npos) {
                if (need_nl ? at(s, e, "\n") : line_end(s, e))
                    v.push_back({p, need_nl ? e + 1 : e, name});
            }
        }
        const size_t nl = s.find('\n', p);
        if (nl == npos) break;
        p = nl + 1;
    }
    return v;
}

// INSN_RE: ^    // 0x([0-9A-F]{8}): ([0-9A-F]{8})$  (re.M)
struct Insn {
    size_t start;
    sv addr;
    uint32_t word;
};
bool insn_at(sv s, size_t p, Insn& in) {
    if (!at(s, p, "    // 0x")) return false;
    size_t q = p + 9;
    for (int k = 0; k < 8; ++k)
        if (q + k >= s.size() || !is_uhex(s[q + k])) return false;
    if (!at(s, q + 8, ": ")) return false;
    const size_t w = q + 10;
    for (int k = 0; k < 8; ++k)
        if (w + k >= s.size() || !is_uhex(s[w + k])) return false;
    if (!line_end(s, w + 8)) return false;
    in.start = p;
    in.addr = s.substr(q, 8);
    in.word = uint32_t(std::stoul(std::string(s.substr(w, 8)), nullptr, 16));
    return true;
}
// Up to `limit` instruction lines of s (all when limit == 0).
std::vector<Insn> insns(sv s, size_t limit = 0) {
    std::vector<Insn> v;
    for (size_t p = s.find("    // 0x"); p != npos; p = s.find("    // 0x", p + 1)) {
        Insn in;
        if (line_start(s, p) && insn_at(s, p, in)) {
            v.push_back(in);
            if (limit && v.size() >= limit) break;
        }
    }
    return v;
}
bool window_matches(const std::vector<Insn>& v, size_t i, const Signature& sig) {
    if (i + sig.length > v.size()) return false;
    Sha256 h;
    for (int k = 0; k < sig.length; ++k) {
        uint32_t w = v[i + k].word;
        if (std::find(sig.wildcards.begin(), sig.wildcards.end(), k) != sig.wildcards.end()) w = 0;
        const uint8_t b[4] = {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w)};
        h.update(b, 4);
    }
    return h.hex() == sig.sha256;
}

// `\b<lit>` search.
bool search_b(sv s, sv lit) {
    for (size_t p = s.find(lit); p != npos; p = s.find(lit, p + 1))
        if (p == 0 || !is_word(s[p - 1])) return true;
    return false;
}

}  // namespace

void Stats::add(const Stats& o) {
    gpr_done += o.gpr_done;
    gpr_skip += o.gpr_skip;
    bctrl += o.bctrl;
    abi_sites += o.abi_sites;
    lazy_sites += o.lazy_sites;
    lazy_saved += o.lazy_saved;
    entry_sw += o.entry_sw;
    entry_tr += o.entry_tr;
    entry_ram += o.entry_ram;
    frame += o.frame;
    native += o.native;
    tail_d += o.tail_d;
    tail_i += o.tail_i;
    ic += o.ic;
}

// ---------------------------------------------------------------- indirect_calls
bool pass_indirect_calls(std::string& text, Stats& st) {
    if (contains(text, k_indirect_calls_MARK)) return false;
    const sv s = text;
    int n = 0;
    // ctx\.lr = (0x[0-9A-Fa-f]+); // save return address\n(\s*)if \((ctx\.ctr|cctr)\) \{ ctx\.pc = \3;
    // (\{ \(void\)NW_F; return; \}|return;) \} else
    std::string out = sub(s, FindLit{s, "ctx.lr = 0x"}, [&](size_t p, size_t& end, std::string& o) {
        size_t q = p + 11;
        const size_t h0 = q;
        q = skip_hex(s, q);
        if (q == h0) return false;
        const sv ret = s.substr(p + 9, q - (p + 9));
        if (!at(s, q, "; // save return address\n")) return false;
        q += 25;
        const size_t i0 = q;
        q = skip_space(s, q);
        const sv ind = s.substr(i0, q - i0);
        if (!at(s, q, "if (")) return false;
        q += 4;
        sv ctr;
        if (at(s, q, "ctx.ctr")) ctr = "ctx.ctr";
        else if (at(s, q, "cctr")) ctr = "cctr";
        else return false;
        q += ctr.size();
        if (!at(s, q, ") { ctx.pc = ")) return false;
        q += 13;
        if (!at(s, q, ctr) || !at(s, q + ctr.size(), "; ")) return false;
        q += ctr.size() + 2;
        sv ex;
        if (at(s, q, "{ (void)NW_F; return; }")) ex = s.substr(q, 23);
        else if (at(s, q, "return;")) ex = s.substr(q, 7);
        else return false;
        q += ex.size();
        if (!at(s, q, " } else ")) return false;
        end = q + 8;
        const std::string call = contains(ex, "NW_F")
                                     ? "(NW_F, nw_pp = nw_call_indirect(ctx), NW_R, nw_pp)"
                                     : "nw_call_indirect(ctx)";
        o = "ctx.lr = " + std::string(ret) + "; // save return address\n" + std::string(ind) +
            "if (" + std::string(ctr) + ") { ctx.pc = " + std::string(ctr) + "; if (!" + call +
            " || ctx.pc != " + std::string(ret) + ") " + std::string(ex) + " } else ";
        return true;
    }, &n);
    if (n) insert_before_first_func(out, k_indirect_calls_DECL);
    st.bctrl += n;
    text = k_indirect_calls_MARK + out;
    return true;
}

bool main_indirect_calls(std::string& text) {
    if (contains(text, "nw_call_indirect")) return false;
    text += k_indirect_calls_HELPER;
    return true;
}

// ---------------------------------------------------------------- abi_reload
namespace {
bool bad_write_at(sv s, size_t q) {
    // g(?:2|13) = |ctx\.gpr\[(?:2|13)\] = (?!g)|g1 = (?!ea;|g1 \+ |g\d+;|nw_rd32\(ctx, nwb, g1 \+ 0\))|
    // ctx\.gpr\[1\] = (?!g1\b)
    if (at(s, q, "g2 = ") || at(s, q, "g13 = ")) return true;
    for (sv a : {sv("ctx.gpr[2] = "), sv("ctx.gpr[13] = ")})
        if (at(s, q, a)) {
            const size_t e = q + a.size();
            if (!(e < s.size() && s[e] == 'g')) return true;
        }
    if (at(s, q, "g1 = ")) {
        const size_t e = q + 5;
        bool neg = at(s, e, "ea;") || at(s, e, "g1 + ") || at(s, e, "nw_rd32(ctx, nwb, g1 + 0)");
        if (!neg && at(s, e, "g")) {
            const size_t d = skip_digits(s, e + 1);
            if (d > e + 1 && at(s, d, ";")) neg = true;
        }
        if (!neg) return true;
    }
    if (at(s, q, "ctx.gpr[1] = ")) {
        const size_t e = q + 13;
        const bool g1 = at(s, e, "g1") && !(e + 2 < s.size() && is_word(s[e + 2]));
        if (!g1) return true;
    }
    return false;
}
bool nonvol_num(sv s, size_t q) {  // 1[4-9]|2\d|3[01]
    if (q + 2 > s.size()) return false;
    const char a = s[q], b = s[q + 1];
    return (a == '1' && b >= '4' && b <= '9') || (a == '2' && is_digit(b)) ||
           (a == '3' && (b == '0' || b == '1'));
}
bool restore_at(sv s, size_t q) {
    size_t e;
    if (at(s, q, "g") && nonvol_num(s, q + 1)) e = q + 3;
    else if (at(s, q, "ctx.gpr[") && nonvol_num(s, q + 8) && at(s, q + 10, "]")) e = q + 11;
    else return false;
    if (!at(s, e, " = ")) return false;
    e += 3;
    return at(s, e, "nw_rd32(") || at(s, e, "ctx.mmu.read32(");
}
// re.search(^\s*(?:...)) over the lines of `body` that do not start with "#define".
template <class F>
bool search_lines(sv body, F f) {
    size_t p = 0;
    while (p <= body.size()) {
        const size_t e = eol(body, p);
        if (!at(body, p, "#define")) {
            size_t q = p;
            while (q < e && is_space(body[q])) ++q;
            if (q < e && f(body, q)) return true;
        }
        if (e == body.size()) break;
        p = e + 1;
    }
    return false;
}
}  // namespace

std::set<std::string> abi_unsafe_functions(const std::string& text) {
    std::set<std::string> bad;
    const sv src = text;
    const auto hdrs = func_headers(src, true, false, false);
    for (size_t i = 0; i < hdrs.size(); ++i) {
        const size_t end = i + 1 < hdrs.size() ? hdrs[i + 1].start : src.size();
        const sv body = src.substr(hdrs[i].start, end - hdrs[i].start);
        if (search_lines(body, bad_write_at)) {
            bad.insert(std::string(hdrs[i].name));
            continue;
        }
        bool has_frame = false;
        for (size_t p = body.find("g1 = ea;"); p != npos && !has_frame;
             p = body.find("g1 = ea;", p + 1)) {
            size_t ls = p;
            while (ls > 0 && body[ls - 1] != '\n') --ls;
            if (!at(body, ls, "#define")) has_frame = true;
        }
        if (!has_frame && search_lines(body, restore_at)) bad.insert(std::string(hdrs[i].name));
    }
    return bad;
}

namespace {
bool volatile_local(sv name) {
    auto all_digits = [](sv x) { return !x.empty() && std::all_of(x.begin(), x.end(), is_digit); };
    auto num = [](sv x) { return std::stoll(std::string(x.size() > 18 ? x.substr(x.size() - 18) : x)); };
    if (!name.empty() && name[0] == 'g' && all_digits(name.substr(1))) {
        // Python int(): big values are neither 0 nor 3..12.
        if (name.size() - 1 > 18) return false;
        const long long n = num(name.substr(1));
        return n == 0 || (n >= 3 && n <= 12);
    }
    if (!name.empty() && (name[0] == 'f' || name[0] == 'q') && all_digits(name.substr(1))) {
        if (name.size() - 1 > 18) return false;
        return num(name.substr(1)) <= 13;
    }
    if (!name.empty() && name[0] == 'c') {
        const size_t d = skip_digits(name, 1);
        if (d > 1 && d < name.size() && name[d] == '_' && d + 1 < name.size() &&
            std::all_of(name.begin() + d + 1, name.end(), is_word)) {
            if (d - 1 > 18) return false;
            const long long n = num(name.substr(1, d - 1));
            return n == 0 || n == 1 || n == 5 || n == 6 || n == 7;
        }
    }
    return true;
}
std::string strip_ws(sv s) {
    size_t a = 0, b = s.size();
    while (a < b && is_space(s[a])) ++a;
    while (b > a && is_space(s[b - 1])) --b;
    return std::string(s.substr(a, b - a));
}
}  // namespace

bool pass_abi_reload(std::string& text, const Recipe& r, const std::set<std::string>& unsafe,
                     Stats& st) {
    if (contains(text, k_abi_reload_MARK)) return false;
    std::string src;
    {
        // NWR_RE: ^#define NW_R \((.*)\)$
        const sv s = text;
        src = sub(s, FindLit{s, "#define NW_R ("}, [&](size_t p, size_t& end, std::string& o) {
            if (!line_start(s, p)) return false;
            const size_t e = eol(s, p);
            if (e < p + 15 || s[e - 1] != ')') return false;
            const sv grp = s.substr(p + 14, e - 1 - (p + 14));
            std::vector<std::string> keep;
            size_t a = 0;
            for (;;) {
                const size_t c = grp.find(',', a);
                const std::string part = strip_ws(grp.substr(a, c == npos ? npos : c - a));
                const size_t eq = part.find('=');
                const std::string lhs = strip_ws(sv(part).substr(0, eq));
                if (part != "0" && volatile_local(lhs)) keep.push_back(part);
                if (c == npos) break;
                a = c + 1;
            }
            keep.push_back("0");
            std::string j;
            for (size_t i = 0; i < keep.size(); ++i) j += (i ? ", " : "") + keep[i];
            o = std::string(s.substr(p, e - p)) + "\n#define NW_RV (" + j + ")";
            end = e;
            return true;
        });
    }
    src = replace_all(src, "#undef NW_R\n", "#undef NW_R\n#undef NW_RV\n");
    int n = 0;
    {
        // ctx\.pc = (0x[0-9A-Fa-f]+); \(NW_F, (\w+)\(ctx\), NW_R\);(\n\s*)if \(ctx\.pc != (0x[0-9A-Fa-f]+)\)
        // \{ \(void\)NW_F; return; \}
        const sv s = src;
        src = sub(s, FindLit{s, "ctx.pc = 0x"}, [&](size_t p, size_t& end, std::string& o) {
            size_t q = skip_hex(s, p + 11);
            if (q == p + 11) return false;
            const sv g1 = s.substr(p + 9, q - (p + 9));
            if (!at(s, q, "; (NW_F, ")) return false;
            q += 9;
            const size_t n0 = q;
            q = skip_word(s, q);
            if (q == n0) return false;
            const sv g2 = s.substr(n0, q - n0);
            if (!at(s, q, "(ctx), NW_R);")) return false;
            q += 13;
            const size_t g3s = q;
            if (!at(s, q, "\n")) return false;
            q = skip_space(s, q + 1);
            const sv g3 = s.substr(g3s, q - g3s);
            if (!at(s, q, "if (ctx.pc != 0x")) return false;
            const size_t h0 = q + 14;
            q = skip_hex(s, q + 16);
            if (q == h0 + 2) return false;
            const sv g4 = s.substr(h0, q - h0);
            if (!at(s, q, ") { (void)NW_F; return; }")) return false;
            end = q + 25;
            const uint64_t t = g1.size() - 2 > 16 ? ~0ull : std::stoull(std::string(g1.substr(2)), nullptr, 16);
            if ((r.no_abi_lo <= t && t < r.no_abi_hi) || unsafe.count(std::string(g2))) {
                o = std::string(s.substr(p, end - p));
                return true;
            }
            ++n;
            o = "ctx.pc = " + std::string(g1) + "; (NW_F, " + std::string(g2) + "(ctx), NW_RV);" +
                std::string(g3) + "if (ctx.pc != " + std::string(g4) + ") return;";
            return true;
        });
    }
    {
        const sv pre = "if (!(NW_F, nw_pp = nw_call_indirect(ctx), NW_R, nw_pp) || ctx.pc != 0x";
        const sv s = src;
        src = sub(s, FindLit{s, pre}, [&](size_t p, size_t& end, std::string& o) {
            const size_t h0 = p + pre.size() - 2;
            const size_t q = skip_hex(s, p + pre.size());
            if (q == p + pre.size()) return false;
            if (!at(s, q, ") { (void)NW_F; return; }")) return false;
            end = q + 25;
            ++n;
            o = "if (!(NW_F, nw_pp = nw_call_indirect(ctx), NW_RV, nw_pp) || ctx.pc != " +
                std::string(s.substr(h0, q - h0)) + ") return;";
            return true;
        });
    }
    st.abi_sites += n;
    text = k_abi_reload_MARK + src;
    return true;
}

// ---------------------------------------------------------------- entry_fast
bool pass_entry_fast(std::string& text, Stats& st) {
    if (contains(text, k_entry_fast_MARK)) return false;
    int a = 0, b = 0, c = 0;
    {
        // ^    if \(ctx\.pc != (0x[0-9A-F]+)\) \{\n        switch \(ctx\.pc\) \{
        const sv s = text;
        const sv pre = "    if (ctx.pc != 0x";
        text = sub(s, FindLit{s, pre}, [&](size_t p, size_t& end, std::string& o) {
            if (!line_start(s, p)) return false;
            const size_t q = skip_uhex(s, p + pre.size());
            if (q == p + pre.size()) return false;
            const sv tail = ") {\n        switch (ctx.pc) {";
            if (!at(s, q, tail)) return false;
            end = q + tail.size();
            o = "    if (!NW_LIKELY(ctx.pc == " + std::string(s.substr(p + 18, q - p - 18)) +
                ")) {\n        switch (ctx.pc) {";
            return true;
        }, &a);
    }
    {
        // ^    if \(nwii::runtime::g_trace_calls && ctx\.pc == (0x[0-9A-F]+)\)
        // nwii::runtime::trace_call\(\1, ctx\);\n
        const sv s = text;
        const sv pre = "    if (nwii::runtime::g_trace_calls && ctx.pc == 0x";
        text = sub(s, FindLit{s, pre}, [&](size_t p, size_t& end, std::string& o) {
            if (!line_start(s, p)) return false;
            const size_t q = skip_uhex(s, p + pre.size());
            if (q == p + pre.size()) return false;
            const sv g = s.substr(p + pre.size() - 2, q - (p + pre.size() - 2));
            const std::string rest = ") nwii::runtime::trace_call(" + std::string(g) + ", ctx);\n";
            if (!at(s, q, rest)) return false;
            end = q + rest.size();
            o = "#if NW_TRACE_CALLS\n    if (nwii::runtime::g_trace_calls && ctx.pc == " +
                std::string(g) + ") nwii::runtime::trace_call(" + std::string(g) +
                ", ctx);\n#endif\n";
            return true;
        }, &b);
    }
    const sv anchor = k_entry_fast_RAM_ANCHOR;
    if (contains(text, anchor)) {
        // \bnw_(rd|wr)(8|16|32|64|f32|f64)\(ctx, nwb, (g1|g2|g13)\b(?! *[*&|^<>])
        const sv s = text;
        text = sub(s, FindLit{s, "nw_"}, [&](size_t p, size_t& end, std::string& o) {
            if (p > 0 && is_word(s[p - 1])) return false;
            const sv op = s.substr(p + 3, 2);
            if (op != "rd" && op != "wr") return false;
            size_t q = p + 5;
            sv size;
            for (sv z : {sv("8"), sv("16"), sv("32"), sv("64"), sv("f32"), sv("f64")})
                if (at(s, q, z) && at(s, q + z.size(), "(")) size = z;
            if (size.empty()) return false;
            q += size.size() + 1;
            if (!at(s, q, "ctx, nwb, ")) return false;
            q += 10;
            const size_t r0 = q;
            const size_t r1 = skip_word(s, q);
            const sv reg = s.substr(r0, r1 - r0);
            if (reg != "g1" && reg != "g2" && reg != "g13") return false;
            size_t k = r1;
            while (k < s.size() && s[k] == ' ') ++k;
            if (k < s.size() && std::strchr("*&|^<>", s[k]) && s[k]) return false;
            end = r1;
            o = "nw_" + std::string(op) + std::string(size) + "_ram(ctx, nwb, " + std::string(reg);
            return true;
        }, &c);
        const size_t at_ = text.find(anchor);
        text.insert(at_ + anchor.size(), k_entry_fast_RAM_HELPERS);
    }
    st.entry_sw += a;
    st.entry_tr += b;
    st.entry_ram += c;
    text = std::string(k_entry_fast_MARK) + k_entry_fast_PRELUDE + text;
    return true;
}

// ---------------------------------------------------------------- frame_pacing
bool pass_frame_pacing(std::string& text, const Recipe& r, Stats& st) {
    if (!r.enable_frame_pacing || contains(text, k_frame_pacing_MARK)) return false;
    const Signature& sig = r.frame_pacing;
    std::string src = text;
    int n = 0;
    const auto v = insns(src);
    for (size_t i = 0; i + sig.length <= v.size(); ++i) {
        if (!window_matches(v, i, sig)) continue;
        if ((v[i + 4].word >> 26) != 18) continue;  // not a bl (words 48xxxxxx-4Bxxxxxx)
        const std::string head(v[i + 3].addr), after(v[i + 5].addr);
        const std::string label = "loc_" + head + ": ;\n";
        const size_t lim = v[i + 3].start;
        if (lim < label.size()) continue;
        const size_t at_ = src.rfind(label, lim - label.size());
        if (at_ == npos) continue;
        size_t fn_start = at_ >= 6 ? src.rfind("\nvoid ", at_ - 6) : npos;
        const sv body_head = fn_start == npos ? sv(src).substr(src.size() - 1, 0)
                                              : sv(src).substr(fn_start, at_ - fn_start);
        const char* r30 = search_b(body_head, "g30 = ctx.gpr[30]") ? "g30" : "ctx.gpr[30]";
        const char* r31 = search_b(body_head, "g31 = ctx.gpr[31]") ? "g31" : "ctx.gpr[31]";
        const std::string flush = contains(body_head, "#define NW_F") ? "(void)NW_F; " : "";
        const std::string check =
            std::string("    // frame_pacing: the frame already took mFrameRate ticks: skip the sleep\n") +
            "    if (" + r30 + " >= (uint32_t)nw_rd8(ctx, nwb, " + r31 +
            " + 8) && nw_skip_frame_wait(ctx)) { " + flush + r30 + " -= 1; goto loc_" + after +
            "; }\n";
        src.insert(at_ + label.size(), check);
        n = 1;
        break;
    }
    if (!n) return false;
    insert_before_first_func(src, k_frame_pacing_DECL);
    text = k_frame_pacing_MARK + src;
    st.frame += n;
    return true;
}

// ---------------------------------------------------------------- native_math
bool pass_native_math(std::string& text, const Recipe& r, Stats& st) {
    if (!r.enable_native_math || contains(text, k_native_math_MARK)) return false;
    const sv src = text;
    const auto funcs = func_headers(src, false, false, true);
    size_t maxlen = 0;
    for (const auto& s : r.native_math) maxlen = std::max(maxlen, size_t(s.length));
    struct Found {
        size_t pos;
        std::string native, addr;
    };
    std::vector<Found> found;
    for (size_t idx = 0; idx < funcs.size(); ++idx) {
        const size_t end = idx + 1 < funcs.size() ? funcs[idx + 1].start : src.size();
        const sv body = src.substr(funcs[idx].end, end - funcs[idx].end);
        const auto words = insns(body, maxlen);
        for (const auto& sig : r.native_math) {
            if (words.size() < size_t(sig.length)) continue;
            if (window_matches(words, 0, sig)) {
                found.push_back({funcs[idx].end, sig.native, std::string(words[0].addr)});
                break;
            }
        }
    }
    if (found.empty()) return false;
    std::string out = text;
    for (auto it = found.rbegin(); it != found.rend(); ++it)
        out.insert(it->pos, "    if (NW_LIKELY(ctx.pc == 0x" + it->addr + ") && " + it->native +
                                "(ctx)) { ctx.pc = ctx.lr; return; } // native_math\n");
    std::set<std::string> names;
    for (const auto& f : found) names.insert(f.native);
    std::string decl;
    for (const auto& nm : names) decl += "extern \"C\" bool " + nm + "(CPUContext& ctx);\n";
    insert_before_first_func(out, decl);
    text = k_native_math_MARK + out;
    st.native += long(found.size());
    return true;
}

// ---------------------------------------------------------------- tail_calls
std::map<std::string, TailTarget> tail_targets(const std::string& main_src) {
    const sv s = main_src;
    auto hex8 = [&](size_t q) {
        for (int k = 0; k < 8; ++k)
            if (q + k >= s.size() || !is_uhex(s[q + k])) return false;
        return true;
    };
    std::map<std::string, std::string> starts;
    std::map<std::string, std::pair<std::string, bool>> lr;
    // \{0x([0-9A-F]{8}), 0x[0-9A-F]{8}, (\w+)\}
    for (size_t p = s.find("{0x"); p != npos;) {
        size_t q = p + 3;
        bool ok = false;
        if (hex8(q) && at(s, q + 8, ", 0x") && hex8(q + 12) && at(s, q + 20, ", ")) {
            const size_t w0 = q + 22, w1 = skip_word(s, w0);
            if (w1 > w0 && at(s, w1, "}")) {
                starts[std::string(s.substr(q, 8))] = std::string(s.substr(w0, w1 - w0));
                ok = true;
                p = s.find("{0x", w1 + 1);
            }
        }
        if (!ok) p = s.find("{0x", p + 1);
    }
    // \{0x([0-9A-F]{8}), (\w+), (true|false)\}
    for (size_t p = s.find("{0x"); p != npos;) {
        size_t q = p + 3;
        bool ok = false;
        if (hex8(q) && at(s, q + 8, ", ")) {
            const size_t w0 = q + 10, w1 = skip_word(s, w0);
            if (w1 > w0 && at(s, w1, ", ")) {
                const bool t = at(s, w1 + 2, "true}"), f = at(s, w1 + 2, "false}");
                if (t || f) {
                    lr[std::string(s.substr(q, 8))] = {std::string(s.substr(w0, w1 - w0)), t};
                    ok = true;
                    p = s.find("{0x", w1 + 2 + (t ? 5 : 6));
                }
            }
        }
        if (!ok) p = s.find("{0x", p + 1);
    }
    std::map<std::string, TailTarget> targets;
    for (const auto& [a, name] : starts) {
        auto it = lr.find(a);
        if (it != lr.end() && it->second.first == name) targets[a] = {name, it->second.second};
    }
    return targets;
}

bool pass_tail_calls(std::string& text, const std::map<std::string, TailTarget>& targets,
                     Stats& st) {
    if (contains(text, k_tail_calls_MARK)) return false;
    const sv src = text;
    const auto funcs = func_headers(src, false, false, true);
    std::string out;
    out.reserve(src.size() + src.size() / 16);
    size_t last = 0;
    long nd = 0, ni = 0;
    auto guarded = [](const std::string& call) {
        return "if (nw_tail_depth < 16) { ++nw_tail_depth; " + call + " --nw_tail_depth; } ";
    };
    for (size_t idx = 0; idx < funcs.size(); ++idx) {
        const size_t end = idx + 1 < funcs.size() ? funcs[idx + 1].start : src.size();
        const sv body = src.substr(funcs[idx].end, end - funcs[idx].end);
        // ENTRY_RE: if \(!NW_LIKELY\(ctx\.pc == 0x([0-9A-F]{8})\)\)
        std::string own;
        for (size_t p = body.find("if (!NW_LIKELY(ctx.pc == 0x"); p != npos;
             p = body.find("if (!NW_LIKELY(ctx.pc == 0x", p + 1)) {
            const size_t q = p + 27;
            bool ok = q + 8 <= body.size();
            for (int k = 0; ok && k < 8; ++k) ok = is_uhex(body[q + k]);
            if (ok && at(body, q + 8, "))")) {
                own = std::string(body.substr(q, 8));
                break;
            }
        }
        // ^(    ctx\.pc = 0x([0-9A-F]{8}); \{ \(void\)(.*?); )return; \}$
        std::string b1 = sub(body, FindLit{body, "    ctx.pc = 0x"},
                             [&](size_t p, size_t& e, std::string& o) {
            if (!line_start(body, p)) return false;
            const size_t q = p + 15;
            for (int k = 0; k < 8; ++k)
                if (q + k >= body.size() || !is_uhex(body[q + k])) return false;
            if (!at(body, q + 8, "; { (void)")) return false;
            const size_t mid = q + 18, le = eol(body, p);
            if (le < mid + 11 || body.substr(le - 11, 11) != "; return; }") return false;
            e = le;
            const std::string t(body.substr(q, 8));
            auto it = targets.find(t);
            if (t == own || it == targets.end()) {
                o = std::string(body.substr(p, le - p));
                return true;
            }
            const std::string call =
                it->second.name + "(ctx);" + (it->second.returns_to_lr ? " ctx.pc = ctx.lr;" : "");
            ++nd;
            o = std::string(body.substr(p, le - 9 - p)) + guarded(call) + "return; }";
            return true;
        });
        const sv b1v = b1;
        std::string b2 = sub(b1v, FindLit{b1v, "    ctx.pc = cctr; { (void)"},
                             [&](size_t p, size_t& e, std::string& o) {
            if (!line_start(b1v, p)) return false;
            const size_t mid = p + 27, le = eol(b1v, p);
            if (le < mid + 11 || b1v.substr(le - 11, 11) != "; return; }") return false;
            e = le;
            ++ni;
            o = std::string(b1v.substr(p, le - 9 - p)) + guarded("(void)nw_call_indirect(ctx);") +
                "return; }";
            return true;
        });
        out.append(src.substr(last, funcs[idx].end - last));
        out.append(b2);
        last = end;
    }
    out.append(src.substr(last));
    if (!nd && !ni) return false;
    insert_before_first_func(out, k_tail_calls_DECL);
    text = k_tail_calls_MARK + out;
    st.tail_d += nd;
    st.tail_i += ni;
    return true;
}

// ---------------------------------------------------------------- indirect_ic
bool pass_indirect_ic(std::string& text, Stats& st) {
    if (contains(text, k_indirect_ic_MARK) || !contains(text, "nw_call_indirect(ctx)")) return false;
    long n = 0;
    for (size_t p = text.find("nw_call_indirect(ctx)"); p != npos;
         p = text.find("nw_call_indirect(ctx)", p + 21))
        ++n;
    std::string out = replace_all(text, "nw_call_indirect(ctx)", "NW_CALL_IND(ctx)");
    insert_before_first_func(out, k_indirect_ic_DECL);
    text = k_indirect_ic_MARK + out;
    st.ic += n;
    return true;
}

bool main_indirect_ic(std::string& text) {
    if (contains(text, "nw_ind_lookup")) return false;
    const std::string anchor = "extern \"C\" bool nw_call_indirect(CPUContext& ctx) {";
    size_t i = text.find(anchor);
    if (i == npos) throw std::runtime_error("indirect_ic: nw_call_indirect not found in main_output.cpp");
    if (!contains(sv(text).substr(0, i), "struct NwIcSite")) {
        text.insert(i, k_indirect_ic_DECL);
        i = text.find(anchor);
    }
    const size_t fill = text.find(
        "extern \"C\" bool nw_call_indirect_fill(CPUContext& ctx, NwIcSite* site) {", i);
    // \r?\n}\r?\n
    size_t j = npos;
    for (size_t p = text.find("\n}", fill != npos ? fill : i); p != npos; p = text.find("\n}", p + 1)) {
        if (at(text, p + 2, "\n")) { j = p + 3; break; }
        if (at(text, p + 2, "\r\n")) { j = p + 4; break; }
    }
    if (j == npos) throw std::runtime_error("indirect_ic: end of nw_call_indirect not found");
    std::string helper = k_indirect_ic_HELPER;
    helper.erase(0, helper.find_first_not_of('\n'));
    if (contains(sv(text).substr(i, j - i), "\r\n")) helper = replace_all(helper, "\n", "\r\n");
    text = text.substr(0, i) + helper + text.substr(j);
    return true;
}

}  // namespace nwii::pp
