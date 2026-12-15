// Text helpers for the C++ port of nWiiRecomp/tools/*.py.
//
// The passes were written as Python regular expressions. Here every pattern
// is a small hand-written matcher with the same semantics on the generated
// code (ASCII, "\n" line ends after read_text): `\w` = [A-Za-z0-9_], `\s` =
// the ASCII whitespace Python's str patterns accept, `^`/`$` in MULTILINE
// mode = start of string or after "\n" / end of string or before "\n". Each
// matcher states the pattern it implements.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace nwii::pp {

using sv = std::string_view;
constexpr size_t npos = std::string::npos;

inline bool is_word(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
inline bool is_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
inline bool is_digit(char c) { return c >= '0' && c <= '9'; }
inline bool is_hex(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
inline bool is_uhex(char c) { return is_digit(c) || (c >= 'A' && c <= 'F'); }
// Python's \s on str: [ \t\n\r\f\v] and \x1c-\x1f (and non-ASCII, absent here).
inline bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v' ||
           (c >= 0x1c && c <= 0x1f);
}

// \b between s[p-1] and s[p].
inline bool word_boundary(sv s, size_t p) {
    const bool a = p > 0 && is_word(s[p - 1]);
    const bool b = p < s.size() && is_word(s[p]);
    return a != b;
}
inline bool at(sv s, size_t p, sv lit) {
    return p <= s.size() && s.size() - p >= lit.size() && s.compare(p, lit.size(), lit) == 0;
}
inline size_t skip_space(sv s, size_t p) {
    while (p < s.size() && is_space(s[p])) ++p;
    return p;
}
inline size_t skip_word(sv s, size_t p) {
    while (p < s.size() && is_word(s[p])) ++p;
    return p;
}
inline size_t skip_digits(sv s, size_t p) {
    while (p < s.size() && is_digit(s[p])) ++p;
    return p;
}
inline size_t skip_hex(sv s, size_t p) {
    while (p < s.size() && is_hex(s[p])) ++p;
    return p;
}
inline size_t skip_uhex(sv s, size_t p) {
    while (p < s.size() && is_uhex(s[p])) ++p;
    return p;
}
inline bool line_start(sv s, size_t p) { return p == 0 || s[p - 1] == '\n'; }
inline bool line_end(sv s, size_t p) { return p == s.size() || s[p] == '\n'; }  // re.M `$`
inline size_t eol(sv s, size_t p) {
    const size_t e = s.find('\n', p);
    return e == npos ? s.size() : e;
}

inline std::string replace_all(sv s, sv from, sv to) {
    std::string out;
    out.reserve(s.size());
    size_t last = 0;
    for (size_t p = s.find(from); p != npos; p = s.find(from, p + from.size())) {
        out.append(s.substr(last, p - last));
        out.append(to);
        last = p + from.size();
    }
    out.append(s.substr(last));
    return out;
}
inline bool contains(sv s, sv x) { return s.find(x) != npos; }

// re.sub driver: `find` gives the next candidate start >= pos (npos when
// none); `match(p, end, repl)` tries the pattern at p. Non-overlapping, left
// to right, as Python does.
template <class Find, class Match>
std::string sub(sv s, Find find, Match match, int* count = nullptr) {
    std::string out;
    size_t last = 0, pos = 0;
    std::string repl;
    while (pos <= s.size()) {
        const size_t p = find(pos);
        if (p == npos || p > s.size()) break;
        size_t end;
        repl.clear();
        if (match(p, end, repl)) {
            if (out.empty()) out.reserve(s.size() + s.size() / 8);
            out.append(s.substr(last, p - last));
            out.append(repl);
            last = pos = end;
            if (count) ++*count;
        } else {
            pos = p + 1;
        }
    }
    if (last == 0) return std::string(s);
    out.append(s.substr(last));
    return out;
}

// Literal-anchored finder.
struct FindLit {
    sv s;
    sv lit;
    size_t operator()(size_t pos) const { return s.find(lit, pos); }
};

// `^(?:static )?void NAME\(CPUContext& ctx\) \{` at a line start; NAME is
// [A-Za-z_]\w* (strict) or \w+. Returns the position after "{" or npos.
inline size_t func_header(sv s, size_t p, bool allow_static, bool strict, sv* name = nullptr) {
    if (!line_start(s, p)) return npos;
    size_t q = p;
    if (allow_static && at(s, q, "static ")) q += 7;
    if (!at(s, q, "void ")) return npos;
    q += 5;
    const size_t n0 = q;
    if (strict ? !(q < s.size() && is_ident_start(s[q])) : !(q < s.size() && is_word(s[q])))
        return npos;
    q = skip_word(s, q);
    if (!at(s, q, "(CPUContext& ctx) {")) return npos;
    if (name) *name = s.substr(n0, q - n0);
    return q + 19;
}
// First `^(?:static )?void [A-Za-z_]\w*\(CPUContext& ctx\) \{$` (re.M) at or after pos.
inline size_t find_func_line(sv s, size_t pos = 0) {
    for (size_t p = pos; p < s.size();) {
        if (line_start(s, p)) {
            const size_t e = func_header(s, p, true, true);
            if (e != npos && line_end(s, e)) return p;
        }
        const size_t nl = s.find('\n', p);
        if (nl == npos) break;
        p = nl + 1;
    }
    return npos;
}
// Python `out[:m.start()] + DECL + out[m.start():]` before the first function.
inline bool insert_before_first_func(std::string& s, sv text) {
    const size_t p = find_func_line(s);
    if (p == npos) return false;
    s.insert(p, text);
    return true;
}

}  // namespace nwii::pp
