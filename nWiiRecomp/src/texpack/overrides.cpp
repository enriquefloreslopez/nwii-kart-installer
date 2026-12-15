// nwii_build_overrides(): disc-file overrides whose controller messages say
// "Xbox Series" instead of "Nintendo GameCube". C++ port of overrides() in
// tools/texpack/texpack.py with bmg.py (replace/messages) and u8.py
// (u8_replace/yaz0_store), byte for byte: same message dedup, same padding,
// same literal-only Yaz0. Reads <game>/files/Scene/UI/*_{M,U,Q}.szs and
// writes the changed archives to <out>/files/Scene/UI/.
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "nwii/nwii_tools.h"
#include "postprocess/postprocess.h"
#include "texpack/core.h"

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

namespace {

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
void put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }

Bytes utf16be(const char* s) {
    Bytes out;
    for (; *s; ++s) { out.push_back(0); out.push_back(uint8_t(*s)); }
    return out;
}

// Python `needle in hay` / bytes.replace (byte level, left to right, no overlap).
size_t find(const Bytes& hay, const Bytes& needle, size_t from = 0) {
    if (needle.empty() || hay.size() < needle.size()) return std::string::npos;
    auto it = std::search(hay.begin() + std::min(from, hay.size()), hay.end(), needle.begin(), needle.end());
    return it == hay.end() ? std::string::npos : size_t(it - hay.begin());
}
Bytes replace_all(const Bytes& in, const Bytes& o, const Bytes& n) {
    Bytes out;
    size_t p = 0;
    for (size_t q; (q = find(in, o, p)) != std::string::npos; p = q + o.size()) {
        out.insert(out.end(), in.begin() + p, in.begin() + q);
        out.insert(out.end(), n.begin(), n.end());
    }
    out.insert(out.end(), in.begin() + p, in.end());
    return out;
}

// bmg.sections: magic -> (offset, size); a repeated magic keeps the last one.
struct Sec { size_t off, size; };
bool sections(const Bytes& d, std::map<std::string, Sec>& out) {
    out.clear();
    size_t off = 0x20;
    while (off + 8 <= d.size()) {
        const std::string magic(reinterpret_cast<const char*>(&d[off]), 4);
        const size_t size = be32(&d[off + 4]);
        if (size == 0) break;
        out[magic] = {off, size};
        off += size;
    }
    return out.count("INF1") && out.count("DAT1");
}

struct Msg { uint32_t index, off; Bytes raw; };
bool messages(const Bytes& d, std::vector<Msg>& res) {
    res.clear();
    std::map<std::string, Sec> s;
    if (!sections(d, s)) return false;
    const size_t io = s["INF1"].off, dofs = s["DAT1"].off, ds = s["DAT1"].size;
    if (io + 16 > d.size() || dofs + 8 > d.size()) return false;
    const uint16_t n = be16(&d[io + 8]), esz = be16(&d[io + 10]);
    const size_t dat_end = std::min(d.size(), dofs + ds);
    const Bytes dat(d.begin() + dofs + 8, d.begin() + std::max(dofs + 8, dat_end));
    for (uint32_t i = 0; i < n; ++i) {
        const size_t e = io + 16 + size_t(i) * esz;
        if (e + 4 > d.size()) return false;
        const uint32_t off = be32(&d[e]);
        size_t end = off;
        while (end + 1 < dat.size()) {
            const uint16_t c = be16(&dat[end]);
            if (c == 0) break;
            if (c == 0x1A) {
                if (end + 2 >= dat.size() || dat[end + 2] == 0) return false;
                end += dat[end + 2];
            } else {
                end += 2;
            }
        }
        Bytes raw;
        if (off < dat.size() && end > off) raw.assign(dat.begin() + off, dat.begin() + std::min(end, dat.size()));
        res.push_back({i, off, std::move(raw)});
    }
    return true;
}

// bmg.replace(d, old, new)
bool bmg_replace(const Bytes& d, const Bytes& o, const Bytes& nn, Bytes& result) {
    std::map<std::string, Sec> s;
    std::vector<Msg> msgs;
    if (!sections(d, s) || !messages(d, msgs)) return false;
    const Sec inf_s = s["INF1"];
    const uint16_t esz = be16(&d[inf_s.off + 10]);
    if (inf_s.off + inf_s.size > d.size()) return false;
    Bytes dat = {0, 0};
    std::map<Bytes, uint32_t> offs;
    Bytes inf(d.begin() + inf_s.off, d.begin() + inf_s.off + inf_s.size);
    for (const auto& m : msgs) {
        if (m.off == 0 && m.raw.empty()) continue;
        auto it = offs.find(m.raw);
        if (it == offs.end()) {
            it = offs.emplace(m.raw, uint32_t(dat.size())).first;
            const Bytes rep = replace_all(m.raw, o, nn);
            dat.insert(dat.end(), rep.begin(), rep.end());
            dat.push_back(0);
            dat.push_back(0);
        }
        const size_t at = 16 + size_t(m.index) * esz;
        if (at + 4 > inf.size()) return false;
        put32(&inf[at], it->second);
    }
    while ((dat.size() + 8) % 32) dat.push_back(0);
    Bytes datsec = {'D', 'A', 'T', '1', 0, 0, 0, 0};
    put32(&datsec[4], uint32_t(dat.size() + 8));
    datsec.insert(datsec.end(), dat.begin(), dat.end());

    std::vector<std::pair<std::string, Sec>> order(s.begin(), s.end());
    std::stable_sort(order.begin(), order.end(),
                     [](const auto& a, const auto& b) { return a.second.off < b.second.off; });
    Bytes body;
    for (const auto& [magic, sec] : order) {
        if (magic == "INF1") body.insert(body.end(), inf.begin(), inf.end());
        else if (magic == "DAT1") body.insert(body.end(), datsec.begin(), datsec.end());
        else {
            if (sec.off + sec.size > d.size()) return false;
            body.insert(body.end(), d.begin() + sec.off, d.begin() + sec.off + sec.size);
        }
    }
    result.assign(d.begin(), d.begin() + 0x20);
    put32(&result[8], uint32_t(0x20 + body.size()));
    result.insert(result.end(), body.begin(), body.end());
    return true;
}

// u8.u8_replace(d, repl)
bool u8_replace(const Bytes& d, const std::map<std::string, Bytes>& repl, Bytes& out) {
    if (d.size() < 16) return false;
    const size_t root = be32(&d[4]), hdr_size = be32(&d[8]), data_off = be32(&d[12]);
    if (root + hdr_size > d.size() || root + 12 > d.size()) return false;
    const uint32_t n = be32(&d[root + 8]);
    const size_t strtab = root + size_t(n) * 12;
    if (strtab > d.size() || size_t(n) * 12 > hdr_size) return false;
    auto nm = [&](uint32_t off) {
        std::string r;
        for (size_t i = strtab + off; i < d.size() && d[i]; ++i) r.push_back(char(d[i]));
        return r;
    };
    Bytes nodes(d.begin() + root, d.begin() + root + hdr_size), data;
    std::vector<std::pair<uint32_t, std::string>> dirs;
    for (uint32_t i = 1; i < n; ++i) {
        while (!dirs.empty() && i >= dirs.back().first) dirs.pop_back();
        uint8_t* e = &nodes[size_t(i) * 12];
        const uint32_t name = uint32_t(e[1]) << 16 | e[2] << 8 | e[3];
        const uint32_t a = be32(e + 4), b = be32(e + 8);
        const std::string full = (dirs.empty() ? std::string() : dirs.back().second) + "/" + nm(name);
        if (e[0] == 1) { dirs.emplace_back(b, full); continue; }
        while (data.size() % 32) data.push_back(0);
        put32(e + 4, uint32_t(data_off + data.size()));
        auto r = repl.find(full);
        if (r != repl.end()) {
            put32(e + 8, uint32_t(r->second.size()));
            data.insert(data.end(), r->second.begin(), r->second.end());
        } else {
            if (size_t(a) + b > d.size()) return false;
            put32(e + 8, b);
            data.insert(data.end(), d.begin() + a, d.begin() + a + b);
        }
    }
    out.assign(d.begin(), d.begin() + root);
    out.insert(out.end(), nodes.begin(), nodes.end());
    if (out.size() < data_off) out.resize(data_off, 0);
    out.insert(out.end(), data.begin(), data.end());
    return true;
}

Bytes yaz0_store(const Bytes& d) {
    Bytes out = {'Y', 'a', 'z', '0', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    put32(&out[4], uint32_t(d.size()));
    out.reserve(16 + d.size() + d.size() / 8 + 1);
    for (size_t i = 0; i < d.size(); i += 8) {
        out.push_back(0xFF);
        out.insert(out.end(), d.begin() + i, d.begin() + std::min(d.size(), i + 8));
    }
    return out;
}

bool ends_with(const std::string& s, const char* suf) {
    const size_t n = std::strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

}  // namespace

extern "C" int nwii_build_overrides(const char* game_dir, const char* out_dir, nwii_progress_cb cb, void* user) {
    using namespace nwii::tex;
    try {
        if (!game_dir || !out_dir) {
            nwii::pp::set_last_error("nwii_build_overrides: game_dir and out_dir are required");
            return 1;
        }
        const fs::path ui = fs::u8path(game_dir) / "files" / "Scene" / "UI";
        const fs::path dst_dir = fs::u8path(out_dir) / "files" / "Scene" / "UI";
        std::vector<std::string> names;
        for (const auto& e : fs::directory_iterator(ui)) {
            const std::string f = e.path().filename().string();
            if (ends_with(f, "_M.szs") || ends_with(f, "_U.szs") || ends_with(f, "_Q.szs")) names.push_back(f);
        }
        std::sort(names.begin(), names.end());
        // TEXT of texpack.py, applied in this order.
        const std::pair<Bytes, Bytes> text[] = {{utf16be("Nintendo GameCube"), utf16be("Xbox Series")},
                                                {utf16be("GameCube"), utf16be("Xbox Series")}};
        int done = 0, written = 0;
        for (const auto& f : names) {
            ++done;
            std::ifstream in(ui / f, std::ios::binary);
            const Bytes raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            Bytes arc;
            std::vector<U8Member> members;
            if (!yaz0(raw, arc) || !u8_list(arc, members)) {
                nwii::pp::set_last_error("nwii_build_overrides: bad archive " + f);
                return 1;
            }
            std::map<std::string, Bytes> repl;
            for (const auto& m : members) {
                if (!ends_with(m.path, ".bmg")) continue;
                const Bytes data(arc.begin() + m.off, arc.begin() + m.off + m.size);
                Bytes cur = data;
                for (const auto& [o, nn] : text) {
                    if (find(cur, o) == std::string::npos) continue;
                    Bytes next;
                    if (!bmg_replace(cur, o, nn, next)) {
                        nwii::pp::set_last_error("nwii_build_overrides: bad BMG " + f + ":" + m.path);
                        return 1;
                    }
                    cur = std::move(next);
                }
                std::vector<Msg> msgs;
                if (cur != data && messages(cur, msgs) && !msgs.empty()) repl[m.path] = std::move(cur);
            }
            if (repl.empty()) continue;
            Bytes rebuilt;
            if (!u8_replace(arc, repl, rebuilt)) {
                nwii::pp::set_last_error("nwii_build_overrides: cannot rebuild " + f);
                return 1;
            }
            const Bytes outb = yaz0_store(rebuilt);
            fs::create_directories(dst_dir);
            const fs::path tmp = dst_dir / (f + ".tmp");
            {
                std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char*>(outb.data()), std::streamsize(outb.size()));
                if (!o) {
                    nwii::pp::set_last_error("nwii_build_overrides: cannot write " + f);
                    return 1;
                }
            }
            fs::rename(tmp, dst_dir / f);
            ++written;
            if (cb) cb(user, "overrides", done, int(names.size()), f.c_str());
        }
        if (cb) cb(user, "done", int(names.size()), int(names.size()),
                   (std::to_string(written) + " archives").c_str());
        return 0;
    } catch (const std::exception& e) {
        nwii::pp::set_last_error(std::string("nwii_build_overrides: ") + e.what());
        return 1;
    }
}
