// C++ port of nWiiRecomp/tools/lazy_flush.py (see there for the why).
#include <algorithm>
#include <bitset>
#include <deque>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "pp_passes.h"
#include "pp_util.h"

namespace nwii::pp {
namespace {
#include "pp_strings.inc"

constexpr size_t kMaxLocals = 256;
using Bits = std::bitset<kMaxLocals>;

// LOCAL = (?:g\d+|f\d+|q\d+|c\d_(?:lt|gt|eq|so)|cctr); returns the end or npos.
size_t local_at(sv s, size_t q) {
    if (q >= s.size()) return npos;
    const char c = s[q];
    if (c == 'g' || c == 'f' || c == 'q') {
        const size_t e = skip_digits(s, q + 1);
        return e > q + 1 ? e : npos;
    }
    if (c == 'c') {
        if (q + 5 <= s.size() && is_digit(s[q + 1]) && s[q + 2] == '_') {
            const sv f = s.substr(q + 3, 2);
            if (f == "lt" || f == "gt" || f == "eq" || f == "so") return q + 5;
        }
        if (at(s, q, "cctr")) return q + 4;
    }
    return npos;
}
bool assign_at(sv s, size_t q, size_t& end) {
    const size_t n = s.size();
    q = skip_space(s, q);
    if (q >= n) return false;
    const char c = s[q];
    if (std::strchr("-+*/%&|^", c) && q + 1 < n && s[q + 1] == '=') {
        if (q + 2 < n && s[q + 2] == '=') return false;
        end = q + 2;
        return true;
    }
    if ((at(s, q, "<<") || at(s, q, ">>")) && q + 2 < n && s[q + 2] == '=') {
        if (q + 3 < n && s[q + 3] == '=') return false;
        end = q + 3;
        return true;
    }
    if (c == '=') {
        if (q + 1 < n && s[q + 1] == '=') return false;
        end = q + 1;
        return true;
    }
    return false;
}

enum Kind { kCall, kInd, kPoll, kBare, kGoto, kPsq, kW };
struct Event {
    Kind kind;
    size_t start, end;
    sv a, b;  // goto label / psq locals / written local
};

// One EVENT_RE alternative at p (in the pattern's order).
bool event_at(sv s, size_t p, Event& ev) {
    const size_t n = s.size();
    const char c = s[p];
    ev.start = p;
    if (c == '(') {
        if (at(s, p, "(NW_F, ")) {
            size_t q = p + 7;
            const size_t q0 = q;
            while (q < n && (is_word(s[q]) || s[q] == ':')) ++q;
            if (q > q0 && at(s, q, "(ctx), NW_R")) {
                size_t e = q + 11;
                if (at(s, e, "V")) ++e;
                if (at(s, e, ")")) {
                    ev.kind = kCall;
                    ev.end = e + 1;
                    return true;
                }
            }
            static const sv ind = "(NW_F, nw_pp = nw_call_indirect(ctx), NW_RV, nw_pp)";
            if (at(s, p, ind)) {
                ev.kind = kInd;
                ev.end = p + ind.size();
                return true;
            }
            static const sv poll = "(NW_F, process_pending_callbacks(ctx))";
            if (at(s, p, poll)) {
                ev.kind = kPoll;
                ev.end = p + poll.size();
                return true;
            }
        }
        if (at(s, p, "(void)NW_F") && !(p + 10 < n && is_word(s[p + 10]))) {
            ev.kind = kBare;
            ev.end = p + 10;
            return true;
        }
        return false;
    }
    if (c == '+' || c == '-') {  // w2: (?:\+\+|--)LOCAL\b
        if (p + 1 < n && s[p + 1] == c) {
            const size_t e = local_at(s, p + 2);
            if (e != npos && !(e < n && is_word(s[e]))) {
                ev.kind = kW;
                ev.a = s.substr(p + 2, e - p - 2);
                ev.end = e;
                return true;
            }
        }
        return false;
    }
    if (!is_word(c)) return false;
    if (at(s, p, "goto loc_")) {
        const size_t e = skip_uhex(s, p + 9);
        if (e > p + 9 && at(s, e, ";")) {
            ev.kind = kGoto;
            ev.a = s.substr(p + 5, e - p - 5);
            ev.end = e + 1;
            return true;
        }
    }
    if (p > 0 && is_word(s[p - 1])) return false;  // psq fails mid-word too, w1/w3 need it
    {   // psq: \w+\(ctx, LOCAL, LOCAL,
        const size_t e = skip_word(s, p);
        if (at(s, e, "(ctx, ")) {
            const size_t a0 = e + 6, a1 = local_at(s, a0);
            if (a1 != npos && at(s, a1, ", ")) {
                const size_t b0 = a1 + 2, b1 = local_at(s, b0);
                if (b1 != npos && at(s, b1, ",")) {
                    ev.kind = kPsq;
                    ev.a = s.substr(a0, a1 - a0);
                    ev.b = s.substr(b0, b1 - b0);
                    ev.end = b1 + 1;
                    return true;
                }
            }
        }
    }
    if (p > 0 && (s[p - 1] == '.' || s[p - 1] == '[')) return false;
    const size_t e = local_at(s, p);
    if (e == npos) return false;
    size_t end;
    if (assign_at(s, e, end)) {  // w1
        ev.kind = kW;
        ev.a = s.substr(p, e - p);
        ev.end = end;
        return true;
    }
    if (at(s, e, "++") || at(s, e, "--")) {  // w3
        ev.kind = kW;
        ev.a = s.substr(p, e - p);
        ev.end = e + 2;
        return true;
    }
    return false;
}

struct Site {
    size_t pos;
    Bits state;
};

std::string process_function(sv body, long& n_sites, long& n_saved) {
    // DEF_F_RE: ^#define NW_F \((.*)\)$
    sv grp;
    bool found = false;
    for (size_t p = body.find("#define NW_F ("); p != npos; p = body.find("#define NW_F (", p + 1)) {
        if (!line_start(body, p)) continue;
        const size_t e = eol(body, p);
        if (e < p + 15 || body[e - 1] != ')') continue;
        grp = body.substr(p + 14, e - 1 - (p + 14));
        found = true;
        break;
    }
    if (!found) return std::string(body);
    // PAIR_RE: (ctx\.[\w\[\]\.]+) = (\w+)
    std::vector<std::pair<std::string, std::string>> pairs;
    for (size_t p = grp.find("ctx."); p != npos;) {
        size_t q = p + 4;
        const size_t q0 = q;
        while (q < grp.size() && (is_word(grp[q]) || grp[q] == '[' || grp[q] == ']' || grp[q] == '.')) ++q;
        bool ok = false;
        if (q > q0 && at(grp, q, " = ")) {
            const size_t w0 = q + 3, w1 = skip_word(grp, w0);
            if (w1 > w0) {
                pairs.push_back({std::string(grp.substr(p, q - p)), std::string(grp.substr(w0, w1 - w0))});
                ok = true;
                p = grp.find("ctx.", w1);
            }
        }
        if (!ok) p = grp.find("ctx.", p + 1);
    }
    if (pairs.empty()) return std::string(body);
    if (pairs.size() > kMaxLocals) throw std::runtime_error("lazy_flush: too many locals");
    std::map<std::string, size_t, std::less<>> index;
    for (size_t i = 0; i < pairs.size(); ++i) index[pairs[i].second] = i;
    Bits full;
    for (size_t i = 0; i < pairs.size(); ++i) full.set(i);

    // NULL_RE: \} else nwii::runtime::note_null_call\((0x[0-9A-F]+), ctx\.lr\);
    std::string b;
    {
        const sv pre = "} else nwii::runtime::note_null_call(0x";
        b = sub(body, FindLit{body, pre}, [&](size_t p, size_t& end, std::string& o) {
            const size_t q = skip_uhex(body, p + pre.size());
            if (q == p + pre.size() || !at(body, q, ", ctx.lr);")) return false;
            end = q + 10;
            o = "} else { (void)NW_F; nwii::runtime::note_null_call(" +
                std::string(body.substr(p + pre.size() - 2, q - (p + pre.size() - 2))) +
                ", ctx.lr); }";
            return true;
        });
    }
    const sv s = b;
    // LABEL_RE: ^(loc_[0-9A-F]+): ;$
    std::vector<size_t> lstart, lend;
    std::vector<sv> names;
    for (size_t p = s.find("loc_"); p != npos; p = s.find("loc_", p + 1)) {
        if (!line_start(s, p)) continue;
        const size_t e = skip_uhex(s, p + 4);
        if (e == p + 4 || !at(s, e, ": ;") || !line_end(s, e + 3)) continue;
        names.push_back(s.substr(p, e - p));
        lstart.push_back(p);
        lend.push_back(e + 3);
    }
    if (names.empty()) return b;
    const size_t n = names.size();
    std::vector<size_t> starts = lend, ends(n);
    for (size_t i = 0; i < n; ++i) ends[i] = i + 1 < n ? lstart[i + 1] : s.size();
    std::map<sv, size_t> pos_of;
    for (size_t i = 0; i < n; ++i) pos_of[names[i]] = i;  // last wins, as the dict
    auto bit = [&](sv name, Bits& st) {
        auto it = index.find(name);
        if (it != index.end()) st.set(it->second);
    };

    auto scan = [&](size_t i, Bits state, std::vector<Site>* sites,
                    std::vector<std::pair<sv, Bits>>* edges) {
        const sv text = s.substr(starts[i], ends[i] - starts[i]);
        long depth = 0;
        size_t last = 0;
        Event ev;
        size_t p = 0;
        while (p < text.size()) {
            if (!event_at(text, p, ev)) {
                ++p;
                continue;
            }
            for (size_t k = last; k < ev.start; ++k) {
                if (text[k] == '{') ++depth;
                else if (text[k] == '}') --depth;
            }
            last = ev.start;
            switch (ev.kind) {
                case kBare:
                    if (sites) sites->push_back({starts[i] + ev.start + 6, state});
                    break;
                case kCall:
                case kInd:
                case kPoll:
                    if (sites) sites->push_back({starts[i] + ev.start + 1, state});
                    if (ev.kind == kCall && depth == 0) state.reset();
                    else if (ev.kind == kInd && depth == 1) state.reset();
                    break;
                case kGoto:
                    if (edges) edges->push_back({ev.a, state});
                    break;
                case kPsq:
                    bit(ev.a, state);
                    bit(ev.b, state);
                    break;
                case kW:
                    bit(ev.a, state);
                    break;
            }
            p = ev.end;
        }
        return state;
    };

    std::vector<Bits> inn(n);
    std::vector<char> has(n, 0), in_work(n, 1);
    has[0] = 1;
    std::deque<size_t> work;
    for (size_t i = 0; i < n; ++i) work.push_back(i);
    std::vector<std::pair<sv, Bits>> edges;
    while (!work.empty()) {
        const size_t i = work.front();
        work.pop_front();
        in_work[i] = 0;
        if (!has[i]) continue;
        edges.clear();
        const Bits out = scan(i, inn[i], nullptr, &edges);
        auto push = [&](size_t j, const Bits& st) {
            const Bits nw = has[j] ? (inn[j] | st) : st;
            if (!has[j] || nw != inn[j]) {
                has[j] = 1;
                inn[j] = nw;
                if (!in_work[j]) {
                    in_work[j] = 1;
                    work.push_back(j);
                }
            }
        };
        if (i + 1 < n) push(i + 1, out);
        for (const auto& [tgt, st] : edges) {
            auto it = pos_of.find(tgt);
            if (it != pos_of.end()) push(it->second, st);
        }
    }

    std::vector<Site> sites;
    for (size_t i = 0; i < n; ++i) scan(i, has[i] ? inn[i] : full, &sites, nullptr);
    std::stable_sort(sites.begin(), sites.end(),
                     [](const Site& x, const Site& y) { return x.pos < y.pos; });

    std::string out;
    out.reserve(s.size() + s.size() / 4);
    size_t last = 0;
    for (const auto& site : sites) {
        if (!at(s, site.pos, "NW_F")) throw std::runtime_error("lazy_flush: site is not NW_F");
        std::string stores;
        size_t k_stores = 0;
        for (size_t k = 0; k < pairs.size(); ++k)
            if (site.state.test(k)) {
                if (k_stores++) stores += ", ";
                stores += pairs[k].first + " = " + pairs[k].second;
            }
        n_saved += long(pairs.size() - k_stores);
        out.append(s.substr(last, site.pos - last));
        if (k_stores) out.append("(").append(stores).append(", 0)");
        else out.append("(void)0");
        last = site.pos + 4;
    }
    out.append(s.substr(last));
    n_sites += long(sites.size());
    return out;
}

}  // namespace

bool pass_lazy_flush(std::string& text, Stats& st) {
    if (contains(text, k_lazy_flush_MARK)) return false;
    const sv src = text;
    std::string out = k_lazy_flush_MARK;
    out.reserve(src.size() + src.size() / 8);
    size_t last = 0, pos = 0;
    // FUNC_RE: ^void (\w+)\(CPUContext& ctx\) \{\n(.*?)^#undef NW_F\n  (re.M | re.S)
    while (pos < src.size()) {
        size_t hdr = npos, body0 = 0;
        for (size_t p = pos; p < src.size();) {
            if (src[p] == 'v' && line_start(src, p)) {
                const size_t e = func_header(src, p, false, false);
                if (e != npos && at(src, e, "\n")) {
                    hdr = p;
                    body0 = e + 1;
                    break;
                }
            }
            const size_t nl = src.find('\n', p);
            if (nl == npos) break;
            p = nl + 1;
        }
        if (hdr == npos) break;
        size_t u = npos;
        for (size_t p = src.find("#undef NW_F\n", body0); p != npos; p = src.find("#undef NW_F\n", p + 1))
            if (line_start(src, p)) {
                u = p;
                break;
            }
        if (u == npos) break;  // no later header can match either
        const std::string nb = process_function(src.substr(body0, u - body0), st.lazy_sites, st.lazy_saved);
        out.append(src.substr(last, body0 - last));
        out.append(nb);
        last = u;
        pos = u + 12;
    }
    out.append(src.substr(last));
    text = std::move(out);
    return true;
}

}  // namespace nwii::pp
