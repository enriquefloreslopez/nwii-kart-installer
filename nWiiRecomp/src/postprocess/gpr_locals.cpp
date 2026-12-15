// C++ port of nWiiRecomp/tools/gpr_locals.py (see there for the why).
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "pp_passes.h"
#include "pp_util.h"

namespace nwii::pp {
namespace {
#include "pp_strings.inc"

// str.splitlines(keepends=True) for ASCII text.
std::vector<sv> split_lines(sv s) {
    std::vector<sv> v;
    size_t start = 0, i = 0;
    const size_t n = s.size();
    while (i < n) {
        const char c = s[i];
        if (c == '\n' || c == '\r' || c == '\v' || c == '\f' || c == '\x1c' || c == '\x1d' ||
            c == '\x1e') {
            size_t e = i + 1;
            if (c == '\r' && e < n && s[e] == '\n') ++e;
            v.push_back(s.substr(start, e - start));
            start = i = e;
        } else {
            ++i;
        }
    }
    if (start < n) v.push_back(s.substr(start));
    return v;
}
sv rstrip_nl(sv s) {
    while (!s.empty() && s.back() == '\n') s.remove_suffix(1);
    return s;
}
std::string py_strip(sv s) {
    size_t a = 0, b = s.size();
    while (a < b && is_space(s[a])) ++a;
    while (b > a && is_space(s[b - 1])) --b;
    return std::string(s.substr(a, b - a));
}
std::string join(const std::vector<std::string>& v, sv sep) {
    std::string o;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) o += sep;
        o += v[i];
    }
    return o;
}

// STMW_RE / LMW_RE:
// \{\n(\s*)uint32_t addr = ([^;]+);\n\s*for \(int i = (\d+); i <= 31; \+\+i\) \{\n
// \s*<STMT>\n\s*addr \+= 4;\n\s*\}\n(\s*)\}
std::string unroll_one(sv s, bool store) {
    const sv stmt = store ? sv("ctx.mmu.write32(addr, ctx.gpr[i]);\n")
                          : sv("ctx.gpr[i] = ctx.mmu.read32(addr);\n");
    return sub(
        s, FindLit{s, "{\n"},
        [&](size_t p, size_t& end, std::string& out) {
            size_t q = p + 2;
            const size_t i0 = q;
            q = skip_space(s, q);
            const sv ind = s.substr(i0, q - i0);
            if (!at(s, q, "uint32_t addr = ")) return false;
            q += 16;
            const size_t b0 = q;
            while (q < s.size() && s[q] != ';') ++q;
            if (q == b0 || q >= s.size()) return false;
            const sv base = s.substr(b0, q - b0);
            if (!at(s, q, ";\n")) return false;
            q = skip_space(s, q + 2);
            if (!at(s, q, "for (int i = ")) return false;
            q += 13;
            const size_t d0 = q;
            q = skip_digits(s, q);
            if (q == d0) return false;
            const int first = std::stoi(std::string(s.substr(d0, q - d0)));
            if (!at(s, q, "; i <= 31; ++i) {\n")) return false;
            q = skip_space(s, q + 18);
            if (!at(s, q, stmt)) return false;
            q = skip_space(s, q + stmt.size());
            if (!at(s, q, "addr += 4;\n")) return false;
            q = skip_space(s, q + 11);
            if (!at(s, q, "}\n")) return false;
            q += 2;
            const size_t g4 = q;
            q = skip_space(s, q);
            const sv ind2 = s.substr(g4, q - g4);
            if (!at(s, q, "}")) return false;
            end = q + 1;
            std::vector<std::string> lines;
            lines.push_back(std::string(ind) + "uint32_t addr = " + std::string(base) + ";");
            for (int i = first; i < 32; ++i) {
                const std::string off = std::to_string(4 * (i - first));
                if (store)
                    lines.push_back(std::string(ind) + "ctx.mmu.write32(addr + " + off +
                                    ", ctx.gpr[" + std::to_string(i) + "]);");
                else
                    lines.push_back(std::string(ind) + "ctx.gpr[" + std::to_string(i) +
                                    "] = ctx.mmu.read32(addr + " + off + ");");
            }
            out = "{\n" + join(lines, "\n") + "\n" + std::string(ind2) + "}";
            return true;
        });
}

// HELPER_CALL_RE: ctx\.pc = (0x[0-9A-Fa-f]+); \w+\(ctx\);\n(\s*)if \(ctx\.pc != 0x[0-9A-Fa-f]+\) return;
std::string inline_reg_helpers(sv s, const Recipe& r) {
    return sub(s, FindLit{s, "ctx.pc = 0x"}, [&](size_t p, size_t& end, std::string& out) {
        size_t q = p + 11;
        const size_t h0 = q;
        q = skip_hex(s, q);
        if (q == h0) return false;
        const sv hex = s.substr(h0, q - h0);
        if (!at(s, q, "; ")) return false;
        q += 2;
        const size_t w0 = q;
        q = skip_word(s, q);
        if (q == w0 || !at(s, q, "(ctx);\n")) return false;
        q += 7;
        const size_t i0 = q;
        q = skip_space(s, q);
        const sv ind = s.substr(i0, q - i0);
        if (!at(s, q, "if (ctx.pc != 0x")) return false;
        q += 16;
        const size_t h1 = q;
        q = skip_hex(s, q);
        if (q == h1 || !at(s, q, ") return;")) return false;
        end = q + 9;
        if (hex.size() > 16) return false;  // not an address (Python: no helper matches)
        const uint64_t t = std::stoull(std::string(hex), nullptr, 16);
        for (const auto& h : r.reg_helpers) {
            if (h.base <= t && t < uint64_t(h.base) + 72 && (t - h.base) % 4 == 0) {
                const int first = 14 + int((t - h.base) / 4);
                const int size = h.kind == "fpr" ? 8 : 4;
                std::vector<std::string> o;
                for (int i = first; i < 32; ++i) {
                    const std::string ea = "ctx.gpr[11] + " + std::to_string(-(32 - i) * size);
                    const std::string ri = std::to_string(i);
                    if (h.kind == "gpr" && h.op == "save")
                        o.push_back("ctx.mmu.write32(" + ea + ", ctx.gpr[" + ri + "]);");
                    else if (h.kind == "gpr")
                        o.push_back("ctx.gpr[" + ri + "] = ctx.mmu.read32(" + ea + ");");
                    else if (h.op == "save")
                        o.push_back("ctx.mmu.write_f64(" + ea + ", ctx.fpr[" + ri + "]);");
                    else
                        o.push_back("ctx.fpr[" + ri + "] = ctx.mmu.read_f64(" + ea + ");");
                }
                out = "// inlined " + h.op + h.kind + "_" + std::to_string(first) + "\n" +
                      std::string(ind) + join(o, "\n" + std::string(ind));
                return true;
            }
        }
        out = std::string(s.substr(p, end - p));
        return true;
    });
}

// PS_CALL_RE: \bctx\.(ps_\w+)\(\s*(\d+)((?:\s*,\s*\d+)*)\s*\)
struct PsCall {
    sv name, d;
    std::vector<std::string> ops;
};
bool ps_call_at(sv s, size_t p, size_t& end, PsCall& m) {
    if (p > 0 && is_word(s[p - 1])) return false;
    const size_t n0 = p + 4;
    const size_t e = skip_word(s, n0);
    if (e - n0 <= 3 || !at(s, e, "(")) return false;
    m.name = s.substr(n0, e - n0);
    size_t q = skip_space(s, e + 1);
    const size_t d0 = q;
    q = skip_digits(s, q);
    if (q == d0) return false;
    m.d = s.substr(d0, q - d0);
    const size_t g3 = q;
    for (;;) {
        size_t t = skip_space(s, q);
        if (!at(s, t, ",")) break;
        t = skip_space(s, t + 1);
        const size_t t0 = t;
        t = skip_digits(s, t);
        if (t == t0) break;
        q = t;
    }
    const sv grp = s.substr(g3, q - g3);
    q = skip_space(s, q);
    if (!at(s, q, ")")) return false;
    end = q + 1;
    m.ops.clear();
    size_t a = 0;
    for (;;) {
        const size_t c = grp.find(',', a);
        const std::string x = py_strip(grp.substr(a, c == npos ? npos : c - a));
        if (!x.empty()) m.ops.push_back(x);
        if (c == npos) break;
        a = c + 1;
    }
    return true;
}

std::string inline_ps(std::string body) {
    {
        const sv s = body;
        body = sub(s, FindLit{s, "ctx.ps_"}, [&](size_t p, size_t& end, std::string& out) {
            PsCall m;
            if (!ps_call_at(s, p, end, m)) return false;
            const char* lane = nullptr;
            if (m.name == "ps_cmpu0" || m.name == "ps_cmpo0") lane = "fpr";
            if (m.name == "ps_cmpu1" || m.name == "ps_cmpo1") lane = "ps1";
            if (!lane || m.ops.size() != 2) {
                out = std::string(s.substr(p, end - p));
                return true;
            }
            const std::string d(m.d), L(lane);
            out = "{ const double x = ctx." + L + "[" + m.ops[0] + "], y = ctx." + L + "[" +
                  m.ops[1] +
                  "]; const bool un = std::isnan(x) || std::isnan(y); ctx.cr[" + d +
                  "].lt = !un && x < y; ctx.cr[" + d + "].gt = !un && x > y; ctx.cr[" + d +
                  "].eq = !un && x == y; ctx.cr[" + d + "].so = un; }";
            return true;
        });
    }
    {
        const sv s = body;
        body = sub(s, FindLit{s, "ctx.ps_"}, [&](size_t p, size_t& end, std::string& out) {
            PsCall m;
            if (!ps_call_at(s, p, end, m)) return false;
            const PsOp* op = nullptr;
            for (const auto& o : k_ps_ops)
                if (m.name == o.name) op = &o;
            if (!op || int(m.ops.size()) != op->nops) {
                out = std::string(s.substr(p, end - p));
                return true;
            }
            std::string code = op->code;
            for (size_t i = 0; i < m.ops.size(); ++i) {
                const std::string a = "a" + std::to_string(i);
                code = replace_all(code, a + "0", "ctx.fpr[" + m.ops[i] + "]");
                code = replace_all(code, a + "1", "ctx.ps1[" + m.ops[i] + "]");
            }
            code = replace_all(code, "r0 =", "const double r0 =");
            code = replace_all(code, "r1 =", "const double r1 =");
            const std::string d(m.d);
            out = "{ " + code + " ctx.fpr[" + d + "] = r0; ctx.ps1[" + d + "] = r1; }";
            return true;
        });
    }
    // PSQ_LOAD_RE / PSQ_STORE_RE: \bctx\.psq_(load|store)\(\s*(\d+)\s*,([^;]*)\);
    for (const char* which : {"load", "store"}) {
        const std::string anchor = std::string("ctx.psq_") + which + "(";
        const sv s = body;
        body = sub(s, FindLit{s, anchor}, [&](size_t p, size_t& end, std::string& out) {
            if (p > 0 && is_word(s[p - 1])) return false;
            size_t q = skip_space(s, p + anchor.size());
            const size_t d0 = q;
            q = skip_digits(s, q);
            if (q == d0) return false;
            const sv d = s.substr(d0, q - d0);
            q = skip_space(s, q);
            if (!at(s, q, ",")) return false;
            const size_t a0 = q + 1;
            const size_t semi = s.find(';', a0);
            if (semi == npos || semi == a0 || s[semi - 1] != ')') return false;
            const sv args = s.substr(a0, semi - 1 - a0);
            end = semi + 1;
            out = std::string("nwpsq_") + which + "(ctx, ctx.fpr[" + std::string(d) +
                  "], ctx.ps1[" + std::string(d) + "]," + std::string(args) + ");";
            return true;
        });
    }
    return body;
}

// CALL_RE: \b((?:[A-Za-z_]\w*::)*[A-Za-z_]\w*)\((ctx(?:,[^;()]*)?)\)
struct CallM {
    size_t start, end;
    sv name, args;
};
bool next_call(sv s, size_t pos, CallM& m) {
    const size_t n = s.size();
    for (size_t k = s.find("(ctx", pos); k != npos; k = s.find("(ctx", k + 1)) {
        size_t e = k + 4;
        bool ok = false;
        if (e < n && s[e] == ')') {
            ok = true;
            ++e;
        } else if (e < n && s[e] == ',') {
            size_t q = e + 1;
            while (q < n && s[q] != ';' && s[q] != '(' && s[q] != ')') ++q;
            if (q < n && s[q] == ')') {
                ok = true;
                e = q + 1;
            }
        }
        if (!ok) continue;
        size_t r0 = k;
        while (r0 > pos && (is_word(s[r0 - 1]) || s[r0 - 1] == ':')) --r0;
        for (size_t c = r0; c < k; ++c) {
            if (!is_ident_start(s[c]) || (c > 0 && is_word(s[c - 1]))) continue;
            size_t q = c;
            for (;;) {
                q = skip_word(s, q);
                if (at(s, q, "::") && q + 2 < n && is_ident_start(s[q + 2])) {
                    q += 2;
                    continue;
                }
                break;
            }
            if (q == k) {
                m.start = c;
                m.end = e;
                m.name = s.substr(c, k - c);
                m.args = s.substr(k + 1, e - 1 - (k + 1));
                return true;
            }
        }
    }
    return false;
}

// MEMBER_RE: \bctx\.(ps_\w+|psq_\w+)\(([^;()]*)\)
bool member_at(sv s, size_t p, size_t& end, sv& name, sv& args) {
    if (p > 0 && is_word(s[p - 1])) return false;
    const size_t n0 = p + 4;
    const size_t e = skip_word(s, n0);
    name = s.substr(n0, e - n0);
    const bool ok = (name.substr(0, 3) == "ps_" && name.size() > 3) ||
                    (name.substr(0, 4) == "psq_" && name.size() > 4);
    if (!ok || !at(s, e, "(")) return false;
    size_t q = e + 1;
    while (q < s.size() && s[q] != ';' && s[q] != '(' && s[q] != ')') ++q;
    if (q >= s.size() || s[q] != ')') return false;
    args = s.substr(e + 1, q - (e + 1));
    end = q + 1;
    return true;
}

// Register files: constant access, local name, C type, any access.
struct RegFile {
    const char* fname;
    const char* anchor;  // "ctx.gpr[" ... or "ctx.ctr"
    const char* any;     // anypat literal, followed by \b
    const char* ctype;
};
const RegFile k_files[] = {
    {"gpr", "ctx.gpr[", "ctx.gpr", "uint32_t"}, {"fpr", "ctx.fpr[", "ctx.fpr", "double"},
    {"ps1", "ctx.ps1[", "ctx.ps1", "double"},   {"cr", "ctx.cr[", "ctx.cr", "bool"},
    {"ctr", "ctx.ctr", "ctx.ctr", "uint32_t"}};

// Constant access of file f at p: end and groups.
bool reg_at(sv s, size_t p, const RegFile& f, size_t& end, sv& g0, sv& g1) {
    const sv a = f.anchor;
    size_t q = p + a.size();
    if (sv(f.fname) == "ctr") {
        if (q < s.size() && is_word(s[q])) return false;
        g0 = sv();
        end = q;
        return true;
    }
    const size_t d0 = q;
    q = skip_digits(s, q);
    if (q == d0 || !at(s, q, "]")) return false;
    g0 = s.substr(d0, q - d0);
    ++q;
    if (sv(f.fname) == "cr") {
        if (!at(s, q, ".") || q + 3 > s.size()) return false;
        const sv fld = s.substr(q + 1, 2);
        if (fld != "lt" && fld != "gt" && fld != "eq" && fld != "so") return false;
        q += 3;
        if (q < s.size() && is_word(s[q])) return false;
        g1 = fld;
    }
    end = q;
    return true;
}

struct Local {
    std::string name, ctype, expr;
};

bool is_assign_at(sv s, size_t q) {
    const size_t n = s.size();
    q = skip_space(s, q);
    if (q >= n) return false;
    const char c = s[q];
    if (std::strchr("-+*/%&|^", c) && q + 1 < n && s[q + 1] == '=')
        return !(q + 2 < n && s[q + 2] == '=');
    if ((at(s, q, "<<") || at(s, q, ">>")) && q + 2 < n && s[q + 2] == '=')
        return !(q + 3 < n && s[q + 3] == '=');
    if (c == '=') return !(q + 1 < n && s[q + 1] == '=');
    return false;
}

std::string transform_function(const std::vector<sv>& lines, const Recipe& r, bool& changed) {
    changed = false;
    std::string body;
    for (size_t i = 1; i + 1 < lines.size(); ++i) body.append(lines[i]);
    body = replace_all(body, "++ctx.inst_count; // loop iterations, for stats\n", "");
    body = unroll_one(body, true);
    body = unroll_one(body, false);
    body = inline_reg_helpers(body, r);
    body = inline_ps(std::move(body));

    auto real_call = [](sv name) {
        return name != "nwpsq_load" && name != "nwpsq_store" &&
               !(name.size() >= 12 && name.substr(name.size() - 12) == "reentry_miss");
    };
    bool has_call = false;
    {
        CallM m;
        for (size_t pos = 0; next_call(body, pos, m); pos = m.end)
            if (real_call(m.name) && m.name != "process_pending_callbacks") {
                has_call = true;
                break;
            }
        if (!has_call) {
            const sv s = body;
            for (size_t p = s.find("ctx.ps"); p != npos; p = s.find("ctx.ps", p + 1)) {
                size_t e;
                sv a, b;
                if (member_at(s, p, e, a, b)) {
                    has_call = true;
                    break;
                }
            }
        }
    }
    const bool is_leaf = !has_call;

    std::vector<Local> locals;
    for (const auto& f : k_files) {
        const sv fname = f.fname;
        if (fname != "gpr" && fname != "ctr" && !r.gpr_locals_files.count(std::string(fname)) &&
            !is_leaf && !r.gpr_locals_all)
            continue;
        const sv s = body;
        const sv anchor = f.anchor;
        // anypat.search(pat.sub("", body))
        std::string stripped = sub(s, FindLit{s, anchor}, [&](size_t p, size_t& end, std::string&) {
            sv a, b;
            return reg_at(s, p, f, end, a, b);
        });
        bool var = false;
        {
            const sv st = stripped, any = f.any;
            for (size_t p = st.find(any); p != npos; p = st.find(any, p + 1)) {
                const size_t q = p + any.size();
                if (q >= st.size() || !is_word(st[q])) {
                    var = true;
                    break;
                }
            }
        }
        if (var) continue;
        std::vector<std::pair<std::string, std::string>> seen;
        auto lname = [&](sv g0, sv g1) {
            if (fname == "ctr") return std::string("cctr");
            if (fname == "cr") return "c" + std::string(g0) + "_" + std::string(g1);
            const char pre = fname == "gpr" ? 'g' : fname == "fpr" ? 'f' : 'q';
            return pre + std::string(g0);
        };
        std::string nb = sub(s, FindLit{s, anchor}, [&](size_t p, size_t& end, std::string& out) {
            sv a, b;
            if (!reg_at(s, p, f, end, a, b)) return false;
            std::pair<std::string, std::string> g{std::string(a), std::string(b)};
            if (std::find(seen.begin(), seen.end(), g) == seen.end()) seen.push_back(g);
            out = lname(a, b);
            return true;
        });
        for (const auto& g : seen) {
            std::string expr;
            if (fname == "ctr")
                expr = "ctx.ctr";
            else {
                expr = "ctx." + std::string(fname) + "[" + g.first + "]";
                if (fname == "cr") expr += "." + g.second;
            }
            locals.push_back({lname(g.first, g.second), f.ctype, expr});
        }
        body = std::move(nb);
    }
    if (locals.empty()) return std::string();
    changed = true;

    std::set<std::string> name_set, written;
    for (const auto& l : locals) name_set.insert(l.name);
    {
        const sv s = body;
        const size_t n = s.size();
        size_t p = 0;
        while (p < n) {
            if (is_word(s[p])) {
                const size_t e = skip_word(s, p);
                const char c = s[p];
                if ((p == 0 || !is_word(s[p - 1])) && (c == 'g' || c == 'f' || c == 'q' || c == 'c') &&
                    is_assign_at(s, e)) {
                    const std::string w(s.substr(p, e - p));
                    if (name_set.count(w)) written.insert(w);
                }
                p = e;
            } else {
                ++p;
            }
        }
        const sv an = "nwpsq_load(ctx, ";
        for (size_t k = s.find(an); k != npos;) {
            size_t q = k + an.size();
            const size_t a0 = q;
            q = skip_word(s, q);
            bool ok = false;
            if (q > a0 && at(s, q, ", ")) {
                const size_t b0 = q + 2;
                const size_t b1 = skip_word(s, b0);
                if (b1 > b0 && at(s, b1, ",")) {
                    written.insert(std::string(s.substr(a0, q - a0)));
                    written.insert(std::string(s.substr(b0, b1 - b0)));
                    ok = true;
                    k = s.find(an, b1 + 1);
                }
            }
            if (!ok) k = s.find(an, k + 1);
        }
        if (name_set.count("cctr")) {
            bool w = false;
            for (size_t k = s.find("cctr"); k != npos && !w; k = s.find("cctr", k + 1)) {
                // \bcctr\s*(?:--|\+\+)
                if (k == 0 || !is_word(s[k - 1])) {
                    const size_t q = skip_space(s, k + 4);
                    if (at(s, q, "--") || at(s, q, "++")) w = true;
                }
                // (?:--|\+\+)\s*cctr\b
                if (k + 4 >= n || !is_word(s[k + 4])) {
                    size_t b = k;
                    while (b > 0 && is_space(s[b - 1])) --b;
                    if (b >= 2 && ((s[b - 2] == '-' && s[b - 1] == '-') ||
                                   (s[b - 2] == '+' && s[b - 1] == '+')))
                        w = true;
                }
            }
            if (w) written.insert("cctr");
        }
    }

    std::vector<std::string> fl, rl;
    for (const auto& l : locals)
        if (written.count(l.name)) fl.push_back(l.expr + " = " + l.name);
    for (const auto& l : locals) rl.push_back(l.name + " = " + l.expr);
    fl.push_back("0");
    rl.push_back("0");
    const std::string flush = "(" + join(fl, ", ") + ")";
    const std::string reload = "(" + join(rl, ", ") + ")";

    body = replace_all(body, "if (process_pending_callbacks(ctx)) return;",
                       "{ if (g_ppc_skip) --g_ppc_skip; else if ((NW_F, "
                       "process_pending_callbacks(ctx))) __nw_raw_return__; }");
    {
        const sv s = body;
        std::string out;
        out.reserve(s.size() + s.size() / 4);
        size_t last = 0;
        CallM m;
        for (size_t pos = 0; next_call(s, pos, m); pos = m.end) {
            out.append(s.substr(last, m.start - last));
            if (m.name == "process_pending_callbacks" || m.name == "nwpsq_load" ||
                m.name == "nwpsq_store")
                out.append(s.substr(m.start, m.end - m.start));
            else
                out.append("(NW_F, ").append(m.name).append("(").append(m.args).append("), NW_R)");
            last = m.end;
        }
        out.append(s.substr(last));
        body = std::move(out);
    }
    {
        const sv s = body;
        body = sub(s, FindLit{s, "ctx.ps"}, [&](size_t p, size_t& end, std::string& out) {
            sv a, b;
            if (!member_at(s, p, end, a, b)) return false;
            out = "(NW_F, ctx." + std::string(a) + "(" + std::string(b) + "), NW_R)";
            return true;
        });
    }
    {
        static const std::pair<const char*, const char*> mmu[] = {
            {"read8", "nw_rd8"},       {"read16", "nw_rd16"},     {"read32", "nw_rd32"},
            {"read64", "nw_rd64"},     {"write8", "nw_wr8"},      {"write16", "nw_wr16"},
            {"write32", "nw_wr32"},    {"write64", "nw_wr64"},    {"read_f32", "nw_rdf32"},
            {"read_f64", "nw_rdf64"},  {"write_f32", "nw_wrf32"}, {"write_f64", "nw_wrf64"}};
        const sv s = body;
        body = sub(s, FindLit{s, "ctx.mmu."}, [&](size_t p, size_t& end, std::string& out) {
            if (p > 0 && is_word(s[p - 1])) return false;
            const size_t e = skip_word(s, p + 8);
            if (!at(s, e, "(")) return false;
            const sv nm = s.substr(p + 8, e - p - 8);
            for (const auto& [k, v] : mmu)
                if (nm == k) {
                    out = std::string(v) + "(ctx, nwb, ";
                    end = e + 1;
                    return true;
                }
            return false;
        });
    }
    {
        const sv s = body;
        body = sub(s, FindLit{s, "return;"}, [&](size_t p, size_t& end, std::string& out) {
            if (p > 0 && (is_word(s[p - 1]) || s[p - 1] == ')')) return false;
            end = p + 7;
            out = "{ (void)NW_F; return; }";
            return true;
        });
    }
    body = replace_all(body, "(void)NW_F; { (void)NW_F; return; }", "(void)NW_F; return;");
    body = replace_all(body, "__nw_raw_return__;", "return;");

    std::vector<std::pair<std::string, std::vector<std::string>>> by_type;
    for (const auto& l : locals) {
        auto it = std::find_if(by_type.begin(), by_type.end(),
                               [&](const auto& t) { return t.first == l.ctype; });
        if (it == by_type.end()) {
            by_type.push_back({l.ctype, {}});
            it = by_type.end() - 1;
        }
        it->second.push_back(l.name + " = " + l.expr);
    }
    std::string decl;
    for (const auto& [t, v] : by_type) decl += "    " + t + " " + join(v, ", ") + ";\n";
    decl += "    uint8_t* const nwb = ctx.mmu.base_; (void)nwb;\n"
            "    bool nw_pp = false; (void)nw_pp;\n"
            "#define NW_F " + flush + "\n#define NW_R " + reload + "\n";
    const std::string tail = "    (void)NW_F;\n#undef NW_F\n#undef NW_R\n" + std::string(lines.back());
    std::string res;
    res.reserve(lines[0].size() + decl.size() + body.size() + tail.size());
    res.append(lines[0]).append(decl).append(body).append(tail);
    return res;
}

}  // namespace

bool pass_gpr_locals(std::string& text, const Recipe& r, Stats& st) {
    const sv mark = k_gpr_locals_MARK;
    if (at(text, 0, mark)) return false;
    const sv src = text;
    const std::vector<sv> lines = split_lines(src);
    std::string out = std::string(mark);
    out.reserve(src.size() * 2);
    bool prelude_done = false;
    size_t i = 0;
    while (i < lines.size()) {
        const sv l = rstrip_nl(lines[i]);
        if (func_header(l, 0, true, true) == l.size()) {
            if (!prelude_done) {
                out += k_gpr_locals_PRELUDE;
                prelude_done = true;
            }
            size_t j = i + 1;
            while (j < lines.size() && rstrip_nl(lines[j]) != "}") ++j;
            const size_t stop = std::min(j + 1, lines.size());
            std::vector<sv> fn(lines.begin() + i, lines.begin() + stop);
            bool changed;
            std::string nw = transform_function(fn, r, changed);
            if (!changed) {
                for (sv x : fn) out.append(x);
                ++st.gpr_skip;
            } else {
                out += nw;
                ++st.gpr_done;
            }
            i = j + 1;
        } else {
            out.append(lines[i]);
            ++i;
        }
    }
    text = std::move(out);
    return true;
}

}  // namespace nwii::pp
