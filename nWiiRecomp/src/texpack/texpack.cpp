// nwii_build_texpack(): the improved texture pack (UI upscale, sharper race
// textures with mips, Xbox controller sprites) generated from the user's own
// extracted disc, in process. Streams one archive at a time, one texture per
// job; finished textures are listed in <out>/.texpack-done so an interrupted
// run resumes where it stopped.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <toml++/toml.hpp>

#include "astcenc.h"
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#include "stb_image.h"

#include "nwii/nwii_tools.h"
#include "postprocess/postprocess.h"
#include "texpack/pipeline.h"

namespace fs = std::filesystem;

namespace nwii::tex {
namespace {

struct Recipe {
    bool ui = true, race = true, xbox = true;
    std::string ui_root = "Scene/UI";
    std::string race_root = "Race";
    // upscale3d.py --only: archives (path under files/) the race pass reads.
    std::string race_only = R"(^Race/(Common\.szs|Course/|Kart/))";
    bool ui_cmpr_any_size = false;  // true: also CMPR UI textures whose size is not a multiple of 8
    RaceParams rp;
    std::vector<std::string> xbox_archives = {"Scene/UI/Race.szs", "Scene/UI/Title.szs"};
    // TPL member name -> "art:body" / "art:glow" (controller picture) or "icon:<RT|LB|RB>"
    std::vector<std::pair<std::string, std::string>> xbox_map = {
        {"tt_gccon_body.tpl", "art:body"}, {"tt_gccon_light.tpl", "art:glow"},
        {"fm_gc_con_new_a.tpl", "icon:RT"}, {"fm_gc_con_new_l.tpl", "icon:LB"},
        {"fm_gc_con_new_r.tpl", "icon:RB"}};
    // "procedural" (default, public): drawn in code. "photo" (private builds
    // only): gccon_body.png / gccon_light.png from xbox_assets.
    std::string xbox_art = "procedural";
    std::string xbox_assets;
};

bool load_recipe(const char* path, Recipe& r, std::string& err) {
    if (!path || !*path) return true;
    toml::table tbl;
    try {
        tbl = toml::parse_file(path);
    } catch (const toml::parse_error& e) {
        err = std::string("recipe: ") + std::string(e.description());
        return false;
    }
    const fs::path base = fs::path(path).parent_path();
    const toml::table* t = tbl["texpack"].as_table();
    if (!t) return true;  // a recipe without [texpack]: defaults
    auto& T = *t;
    r.ui = T["ui"].value_or(r.ui);
    r.race = T["race"].value_or(r.race);
    r.xbox = T["xbox"].value_or(r.xbox);
    r.ui_root = T["ui_root"].value_or(r.ui_root);
    r.race_root = T["race_root"].value_or(r.race_root);
    r.race_only = T["race_only"].value_or(r.race_only);
    r.ui_cmpr_any_size = T["ui_cmpr_any_size"].value_or(r.ui_cmpr_any_size);
    r.rp.scale = T["race_scale"].value_or(r.rp.scale);
    r.rp.max_side = T["race_max_side"].value_or(r.rp.max_side);
    r.rp.sharpen = float(T["race_sharpen"].value_or(double(r.rp.sharpen)));
    r.rp.mip_sharpen = float(T["race_mip_sharpen"].value_or(double(r.rp.mip_sharpen)));
    r.rp.detail = float(T["race_detail"].value_or(double(r.rp.detail)));
    if (auto a = T["xbox_assets"].value<std::string>()) {
        fs::path p(*a);
        r.xbox_assets = (p.is_absolute() ? p : base / p).string();
    }
    r.xbox_art = T["xbox_art"].value_or(r.xbox_art);
    if (r.xbox_art != "procedural" && r.xbox_art != "photo") {
        err = "recipe: xbox_art must be \"procedural\" or \"photo\"";
        return false;
    }
    if (auto arr = T["xbox_archives"].as_array()) {
        r.xbox_archives.clear();
        for (auto& e : *arr)
            if (auto s = e.value<std::string>()) r.xbox_archives.push_back(*s);
    }
    if (auto m = T["xbox_map"].as_table()) {
        r.xbox_map.clear();
        for (auto& [k, v] : *m)
            if (auto s = v.value<std::string>()) r.xbox_map.emplace_back(std::string(k.str()), *s);
    }
    return true;
}

std::string stem_of(int w, int h, int fmt, uint64_t hash) {
    char b[96];
    std::snprintf(b, sizeof b, "tex_%dx%d_%d_%016llx", w, h, fmt, (unsigned long long)hash);
    return b;
}

bool read_file(const fs::path& p, std::vector<uint8_t>& d) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    d.resize(size_t(f.tellg()));
    f.seekg(0);
    return bool(f.read(reinterpret_cast<char*>(d.data()), std::streamsize(d.size())));
}

bool write_atomic(const fs::path& p, const std::vector<uint8_t>& d) {
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f || !f.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()))) return false;
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(p, ec);
        fs::rename(tmp, p, ec);
    }
    return !ec;
}

// ---------------------------------------------------------------- ASTC
struct CtxKey {
    int bx, by;
    float q;
    unsigned flags;
    int a;
    float cw[4];
    bool operator<(const CtxKey& o) const {
        return std::tie(bx, by, q, flags, a, cw[0], cw[1], cw[2], cw[3]) <
               std::tie(o.bx, o.by, o.q, o.flags, o.a, o.cw[0], o.cw[1], o.cw[2], o.cw[3]);
    }
};
struct CtxCache {
    std::map<CtxKey, astcenc_context*> m;
    ~CtxCache() {
        for (auto& [k, c] : m) astcenc_context_free(c);
    }
};

}  // namespace

bool astc_encode(const AstcSpec& sp, const OutImage& im, std::vector<uint8_t>& file, std::string& err) {
    static thread_local CtxCache cache;
    unsigned flags = ASTCENC_FLG_SELF_DECOMPRESS_ONLY;
    if (sp.perceptual) flags |= ASTCENC_FLG_USE_PERCEPTUAL;
    if (sp.a_radius) flags |= ASTCENC_FLG_USE_ALPHA_WEIGHT;
    const CtxKey key{sp.bx, sp.by, sp.quality, flags, sp.a_radius, {sp.cw[0], sp.cw[1], sp.cw[2], sp.cw[3]}};
    astcenc_context*& ctx = cache.m[key];
    if (!ctx) {
        astcenc_config cfg;
        astcenc_error e = astcenc_config_init(ASTCENC_PRF_LDR, unsigned(sp.bx), unsigned(sp.by), 1, sp.quality, flags, &cfg);
        if (e != ASTCENC_SUCCESS) { err = astcenc_get_error_string(e); return false; }
        cfg.a_scale_radius = unsigned(sp.a_radius);
        if (sp.cw[0] != 1.f || sp.cw[1] != 1.f || sp.cw[2] != 1.f || sp.cw[3] != 1.f) {  // -cw (else keep
            cfg.cw_r_weight = sp.cw[0];                                                   // the perceptual
            cfg.cw_g_weight = sp.cw[1];                                                   // weights)
            cfg.cw_b_weight = sp.cw[2];
            cfg.cw_a_weight = sp.cw[3];
        }
        e = astcenc_context_alloc(&cfg, 1, &ctx, nullptr);
        if (e != ASTCENC_SUCCESS) { ctx = nullptr; err = astcenc_get_error_string(e); return false; }
    }
    void* slices[1] = {const_cast<uint8_t*>(im.rgba.data())};
    astcenc_image img{unsigned(im.w), unsigned(im.h), 1, ASTCENC_TYPE_U8, slices};
    const astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, sp.rgb1 ? ASTCENC_SWZ_1 : ASTCENC_SWZ_A};
    const size_t bxn = (size_t(im.w) + sp.bx - 1) / sp.bx, byn = (size_t(im.h) + sp.by - 1) / sp.by;
    file.assign(16 + bxn * byn * 16, 0);
    const astcenc_error e = astcenc_compress_image(ctx, &img, &swz, file.data() + 16, file.size() - 16, 0);
    astcenc_compress_reset(ctx);
    if (e != ASTCENC_SUCCESS) { err = astcenc_get_error_string(e); return false; }
    uint8_t* h = file.data();
    h[0] = 0x13; h[1] = 0xAB; h[2] = 0xA1; h[3] = 0x5C;
    h[4] = uint8_t(sp.bx); h[5] = uint8_t(sp.by); h[6] = 1;
    const unsigned dims[3] = {unsigned(im.w), unsigned(im.h), 1};
    for (int i = 0; i < 3; ++i) {
        h[7 + 3 * i] = uint8_t(dims[i]);
        h[8 + 3 * i] = uint8_t(dims[i] >> 8);
        h[9 + 3 * i] = uint8_t(dims[i] >> 16);
    }
    return true;
}

namespace {

// ---------------------------------------------------------------- jobs
enum class Kind { Ui, Race, Xbox };
struct Job {
    Kind kind = Kind::Ui;
    std::string stem, sprite;
    bool kart = false;
    TexRef tex;
    std::vector<std::vector<uint8_t>> data;  // owned copies of the levels' texels
};

Job make_job(Kind k, const std::string& stem, const TexRef& t) {
    Job j;
    j.kind = k;
    j.stem = stem;
    j.tex = t;
    j.tex.levels.clear();
    for (const auto& lv : t.levels) {
        j.data.emplace_back(lv.raw, lv.raw + lv.size);
        j.tex.levels.push_back({lv.w, lv.h, j.data.back().data(), lv.size});
    }
    if (j.data.empty()) {
        j.data.emplace_back(t.raw, t.raw + t.size);
        j.tex.levels.push_back({t.w, t.h, j.data.back().data(), t.size});
    }
    j.tex.raw = j.tex.levels[0].raw;
    j.tex.size = j.tex.levels[0].size;
    return j;
}

class Builder {
public:
    Builder(const Recipe& r, fs::path game, fs::path out, int threads, nwii_progress_cb cb, void* user)
        : r_(r), files_(std::move(game) / "files"), out_(std::move(out)), nthreads_(threads), cb_(cb), user_(user) {}

    int run() {
        std::error_code ec;
        fs::create_directories(out_ / "mips", ec);
        if (ec) return fail("cannot create " + (out_ / "mips").string());
        if (fs::exists(out_ / ".texpack-complete")) {
            report("done", 1, 1, "pack already complete");
            return 0;
        }
        load_done();
        done_log_.open(out_ / ".texpack-done", std::ios::app);
        start_workers();
        if (r_.xbox) xbox_prepass();
        if (r_.ui) stage_ui();
        drain();
        if (r_.race) stage_race();
        drain();
        stop_workers();
        if (failures_) return fail(std::to_string(failures_.load()) + " textures failed, first: " + first_error_);
        std::ofstream(out_ / ".texpack-complete") << written_.load() << "\n";
        report("done", 1, 1, "texture pack complete: " + std::to_string(written_.load()) + " textures written");
        return 0;
    }

private:
    const Recipe& r_;
    fs::path files_, out_;
    int nthreads_;
    nwii_progress_cb cb_;
    void* user_;
    std::mutex cb_mu_, q_mu_, done_mu_;
    std::condition_variable q_cv_, q_space_, q_idle_;
    std::deque<Job> q_;
    int busy_ = 0;
    bool stop_ = false;
    std::vector<std::thread> workers_;
    std::unordered_set<std::string> done_;
    std::ofstream done_log_;
    std::unordered_map<std::string, std::string> xbox_stems_;  // stem -> sprite
    std::unordered_set<std::string> ui_made_;                  // stems the UI pass writes (race excludes them)
    std::atomic<int> failures_{0}, written_{0};
    std::string first_error_;

    void report(const char* stage, int done, int total, const std::string& msg) {
        if (!cb_) return;
        std::lock_guard<std::mutex> lk(cb_mu_);
        cb_(user_, stage, done, total, msg.c_str());
    }
    int fail(const std::string& m) {
        nwii::pp::set_last_error(m);
        report("error", 0, 0, m);
        return 1;
    }

    void load_done() {
        std::ifstream f(out_ / ".texpack-done");
        std::string line;
        while (std::getline(f, line))
            if (!line.empty()) done_.insert(line);
        if (!done_.empty()) report("resume", int(done_.size()), 0, "resuming: " + std::to_string(done_.size()) + " textures already done");
    }
    bool is_done(const std::string& s) {
        std::lock_guard<std::mutex> lk(done_mu_);
        return done_.count(s) != 0;
    }
    void mark_done(const std::string& s) {
        std::lock_guard<std::mutex> lk(done_mu_);
        done_.insert(s);
        done_log_ << s << "\n";
        done_log_.flush();
    }

    // ---- worker pool (bounded queue keeps memory flat)
    void start_workers() {
        int n = nthreads_ > 0 ? nthreads_ : int(std::thread::hardware_concurrency());
        if (n < 1) n = 1;
        for (int i = 0; i < n; ++i) workers_.emplace_back([this] { worker(); });
    }
    void submit(Job&& j) {
        std::unique_lock<std::mutex> lk(q_mu_);
        q_space_.wait(lk, [&] { return q_.size() < workers_.size() * 2; });
        q_.push_back(std::move(j));
        q_cv_.notify_one();
    }
    void drain() {
        std::unique_lock<std::mutex> lk(q_mu_);
        q_idle_.wait(lk, [&] { return q_.empty() && busy_ == 0; });
    }
    void stop_workers() {
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            stop_ = true;
        }
        q_cv_.notify_all();
        for (auto& t : workers_) t.join();
    }
    void worker() {
        while (true) {
            Job j;
            {
                std::unique_lock<std::mutex> lk(q_mu_);
                q_cv_.wait(lk, [&] { return stop_ || !q_.empty(); });
                if (q_.empty()) return;
                j = std::move(q_.front());
                q_.pop_front();
                ++busy_;
                q_space_.notify_one();
            }
            std::string err;
            bool ok = false;
            try {
                ok = run_job(j, err);
            } catch (const std::exception& e) {
                err = e.what();
            }
            if (!ok) {
                if (failures_++ == 0) first_error_ = j.stem + ": " + err;
            }
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                --busy_;
                if (q_.empty() && busy_ == 0) q_idle_.notify_all();
            }
        }
    }

    bool put(const fs::path& p, const OutImage& im, const AstcSpec& sp, std::string& err) {
        static const char* dump = std::getenv("NWII_TEXPACK_DUMP");  // debug: raw RGBA beside the .astc
        if (dump && *dump) {
            std::vector<uint8_t> raw(8);
            for (int i = 0; i < 4; ++i) { raw[i] = uint8_t(im.w >> (8 * i)); raw[4 + i] = uint8_t(im.h >> (8 * i)); }
            raw.insert(raw.end(), im.rgba.begin(), im.rgba.end());
            write_atomic(fs::path(p).replace_extension(".rgba"), raw);
        }
        std::vector<uint8_t> f;
        if (!astc_encode(sp, im, f, err)) return false;
        if (!write_atomic(p, f)) { err = "cannot write " + p.string(); return false; }
        return true;
    }

    bool run_job(const Job& j, std::string& err) {
        const fs::path l0 = out_ / (j.stem + ".astc");
        if (j.kind == Kind::Xbox) {
            OutImage im;
            if (j.sprite.rfind("icon:", 0) == 0) {
                if (!xbox_icon(j.sprite.substr(5), im, err)) return false;
            } else if (r_.xbox_art == "procedural") {
                OutImage body, glow;
                if (!xbox_body(body, glow, err)) return false;
                im = j.sprite == "art:glow" ? std::move(glow) : std::move(body);
            } else {
                const fs::path p = fs::path(r_.xbox_assets) / photo_name(j.sprite);
                int w, h, n;
                stbi_uc* px = stbi_load(p.string().c_str(), &w, &h, &n, 4);
                if (!px) { err = "cannot load " + p.string(); return false; }
                im.w = w; im.h = h;
                im.rgba.assign(px, px + size_t(w) * h * 4);
                stbi_image_free(px);
            }
            if (!put(l0, im, xbox_spec(), err)) return false;
        } else if (j.kind == Kind::Ui) {
            const UiResult r = ui_process(j.tex);
            if (r.skip) return true;
            if (!put(l0, r.img, r.spec, err)) return false;
        } else {
            const RaceResult r = race_process(j.tex, j.kart, r_.rp);
            if (r.cls == "skip") return true;
            for (size_t L = 1; L < r.levels.size(); ++L)
                if (!put(out_ / "mips" / (j.stem + "." + std::to_string(L) + ".astc"), r.levels[L], r.spec, err))
                    return false;
            if (!put(l0, r.levels[0], r.spec, err)) return false;
        }
        mark_done(j.stem);
        ++written_;
        return true;
    }

    // ---- scanning
    std::vector<std::pair<std::string, fs::path>> list_szs(const std::string& root) {
        std::vector<std::pair<std::string, fs::path>> v;
        std::error_code ec;
        const fs::path base = files_ / root;
        for (fs::recursive_directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file() || it->path().extension() != ".szs") continue;
            std::string rel = fs::relative(it->path(), files_).generic_string();
            v.emplace_back(rel, it->path());
        }
        // upscale3d.py sorts os.path.join() paths: Windows separators.
        auto key = [](std::string s) {
            std::replace(s.begin(), s.end(), '/', '\\');
            return s;
        };
        std::sort(v.begin(), v.end(), [&](const auto& a, const auto& b) { return key(a.first) < key(b.first); });
        return v;
    }

    bool open_archive(const fs::path& p, std::vector<uint8_t>& dec, std::vector<U8Member>& members) {
        std::vector<uint8_t> raw;
        if (!read_file(p, raw) || !yaz0(raw, dec)) return false;
        return u8_list(dec, members);
    }

    static std::string photo_name(const std::string& sprite) {
        return sprite == "art:glow" ? "gccon_light.png" : "gccon_body.png";
    }
    static std::string basename(const std::string& p) {
        const auto s = p.rfind('/');
        return s == std::string::npos ? p : p.substr(s + 1);
    }
    static bool ends_with(const std::string& s, const char* suf) {
        const size_t n = std::strlen(suf);
        if (s.size() < n) return false;
        for (size_t i = 0; i < n; ++i)
            if (std::tolower(static_cast<unsigned char>(s[s.size() - n + i])) != suf[i]) return false;
        return true;
    }

    void xbox_prepass() {
        bool have_assets = !r_.xbox_assets.empty();
        for (const auto& arc : r_.xbox_archives) {
            std::vector<uint8_t> dec;
            std::vector<U8Member> mem;
            if (!open_archive(files_ / arc, dec, mem)) continue;
            for (const auto& m : mem) {
                const std::string name = basename(m.path);
                for (const auto& [tpl, sprite] : r_.xbox_map) {
                    if (name != tpl) continue;
                    if (sprite.rfind("art:", 0) == 0 && r_.xbox_art == "photo" &&
                        (!have_assets || !fs::exists(fs::path(r_.xbox_assets) / photo_name(sprite))))
                        continue;  // no photo asset: the UI upscale of the original stays
                    std::vector<TexRef> ims;
                    tpl_images(dec.data() + m.off, m.size, ims);
                    for (const auto& t : ims)
                        xbox_stems_.emplace(stem_of(t.w, t.h, t.fmt, fnv64(t.raw, t.size)), sprite);
                }
            }
        }
        report("xbox", int(xbox_stems_.size()), int(xbox_stems_.size()),
               std::to_string(xbox_stems_.size()) + " controller textures get Xbox sprites");
    }

    void stage_ui() {
        const auto arcs = list_szs(r_.ui_root);
        std::unordered_set<std::string> seen;
        int ai = 0, queued = 0;
        for (const auto& [rel, path] : arcs) {
            ++ai;
            std::vector<uint8_t> dec;
            std::vector<U8Member> mem;
            if (!open_archive(path, dec, mem)) continue;
            for (const auto& m : mem) {
                std::vector<TexRef> ims;
                if (ends_with(m.path, ".tpl")) tpl_images(dec.data() + m.off, m.size, ims);
                else if (ends_with(m.path, ".brres")) brres_tex0_ui(dec.data() + m.off, m.size, ims);
                else continue;
                for (const auto& t : ims) {
                    if (!gx_decodable(t.fmt)) continue;
                    // upscale.py's CMPR decoder raised on sizes that are not a
                    // multiple of 8, so the reference pack has no such UI textures.
                    if (t.fmt == 14 && !r_.ui_cmpr_any_size && (t.w % 8 || t.h % 8)) continue;
                    const std::string stem = stem_of(t.w, t.h, t.fmt, fnv64(t.raw, t.size));
                    if (!seen.insert(stem).second) continue;
                    const auto xb = xbox_stems_.find(stem);
                    if (xb != xbox_stems_.end()) {
                        ui_made_.insert(stem);
                        if (is_done(stem)) continue;
                        Job j = make_job(Kind::Xbox, stem, t);
                        j.sprite = xb->second;
                        submit(std::move(j));
                        ++queued;
                        continue;
                    }
                    if (is_done(stem)) { ui_made_.insert(stem); continue; }
                    const auto rgba = gx_decode(t.raw, t.w, t.h, t.fmt);
                    if (!ui_wanted(rgba, t.w, t.h)) continue;
                    ui_made_.insert(stem);
                    submit(make_job(Kind::Ui, stem, t));
                    ++queued;
                }
            }
            report("ui", ai, int(arcs.size()), rel + " (" + std::to_string(queued) + " textures queued)");
        }
    }

    void stage_race() {
        auto arcs = list_szs(r_.race_root);
        if (!r_.race_only.empty()) {
            const std::regex rx(r_.race_only);
            arcs.erase(std::remove_if(arcs.begin(), arcs.end(),
                                      [&](const auto& a) { return !std::regex_search(a.first, rx); }),
                       arcs.end());
        }
        std::unordered_set<std::string> seen(ui_made_.begin(), ui_made_.end());
        int ai = 0, queued = 0;
        for (const auto& [rel, path] : arcs) {
            ++ai;
            std::vector<uint8_t> dec;
            std::vector<U8Member> mem;
            if (!open_archive(path, dec, mem)) continue;
            const bool kart = rel.rfind("Race/Kart/", 0) == 0;
            for (const auto& m : mem) {
                std::vector<TexRef> ims;
                if (m.path.size() >= 6 && m.path.compare(m.path.size() - 6, 6, ".brres") == 0)
                    brres_tex0_race(dec.data() + m.off, m.size, ims);
                else if (m.path.size() >= 4 && m.path.compare(m.path.size() - 4, 4, ".tpl") == 0)
                    tpl_images(dec.data() + m.off, m.size, ims);
                else
                    continue;
                for (const auto& t : ims) {
                    const std::string stem = stem_of(t.w, t.h, t.fmt, fnv64(t.raw, t.size));
                    if (!seen.insert(stem).second) continue;
                    if (is_done(stem)) continue;
                    Job j = make_job(Kind::Race, stem, t);
                    j.kart = kart;
                    submit(std::move(j));
                    ++queued;
                }
            }
            report("race", ai, int(arcs.size()), rel + " (" + std::to_string(queued) + " textures queued)");
        }
    }
};

}  // namespace
}  // namespace nwii::tex

extern "C" int nwii_build_texpack(const char* game_dir, const char* out_dir, const char* recipe, int threads,
                                  nwii_progress_cb cb, void* user) {
    using namespace nwii::tex;
    try {
        if (!game_dir || !out_dir) {
            nwii::pp::set_last_error("nwii_build_texpack: game_dir and out_dir are required");
            return 1;
        }
        Recipe r;
        std::string err;
        if (!load_recipe(recipe, r, err)) {
            nwii::pp::set_last_error(err);
            return 1;
        }
        Builder b(r, fs::u8path(game_dir), fs::u8path(out_dir), threads, cb, user);
        return b.run();
    } catch (const std::exception& e) {
        nwii::pp::set_last_error(std::string("nwii_build_texpack: ") + e.what());
        return 1;
    }
}
