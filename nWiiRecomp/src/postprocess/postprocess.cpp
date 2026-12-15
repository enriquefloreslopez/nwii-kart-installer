// Driver of the post-export passes: loads the export into memory, runs the
// nine passes in the order of tools/postprocess.py (files in parallel where
// the Python passes are independent per file), writes back what changed.
//
// Output is byte-for-byte what `python tools/postprocess.py <dir>` writes on
// the same platform: files are read with universal newlines and written with
// the platform's line end (os.linesep), files no pass touched keep their
// bytes. recipe [postprocess] newline = "lf" | "crlf" overrides.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <toml++/toml.hpp>

#include "nwii/nwii_tools.h"
#include "pp_passes.h"
#include "pp_util.h"
#include "postprocess.h"

namespace fs = std::filesystem;

namespace nwii::pp {

namespace {
thread_local std::string g_last_error;

std::string read_universal(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read " + p.string());
    std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (raw.find('\r') == npos) return raw;
    std::string s;
    s.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') {
            s += '\n';
            if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
        } else {
            s += raw[i];
        }
    }
    return s;
}

void write_text(const fs::path& p, const std::string& s, bool crlf) {
    std::string out;
    const std::string* data = &s;
    if (crlf) {
        out.reserve(s.size() + s.size() / 24);
        for (char c : s) {
            if (c == '\n') out += '\r';
            out += c;
        }
        data = &out;
    }
    const fs::path tmp = p.string() + ".pp-tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) throw std::runtime_error("cannot write " + tmp.string());
        f.write(data->data(), std::streamsize(data->size()));
        if (!f) throw std::runtime_error("write failed: " + tmp.string());
    }
    fs::rename(tmp, p);
}

uint32_t to_u32(const toml::node& n) {
    if (auto v = n.value<int64_t>()) return uint32_t(*v);
    if (auto v = n.value<std::string>()) return uint32_t(std::stoul(*v, nullptr, 16));
    throw std::runtime_error("recipe: expected an address");
}

Signature parse_sig(const toml::table& t) {
    Signature s;
    s.native = t["native"].value_or(std::string());
    s.length = int(t["length"].value_or(int64_t(0)));
    if (auto a = t["wildcards"].as_array())
        for (auto& w : *a) s.wildcards.push_back(int(w.value_or(int64_t(-1))));
    s.sha256 = t["sha256"].value_or(std::string());
    if (s.length <= 0 || s.sha256.size() != 64) throw std::runtime_error("recipe: bad signature");
    return s;
}
}  // namespace

const std::string& last_error() { return g_last_error; }
void set_last_error(std::string e) { g_last_error = std::move(e); }

void load_recipe(const std::string& path, Recipe& r, Options& o) {
    const toml::table tbl = toml::parse_file(path);
    const toml::table* pp = tbl["postprocess"].as_table();
    if (!pp) return;
    const toml::table& t = *pp;
    if (auto a = t["gpr_locals_files"].as_array()) {
        r.gpr_locals_files.clear();
        for (auto& v : *a) r.gpr_locals_files.insert(v.value_or(std::string()));
        r.gpr_locals_files.erase("");
    }
    r.gpr_locals_all = t["gpr_locals_all"].value_or(r.gpr_locals_all);
    if (auto a = t["no_abi"].as_array(); a && a->size() == 2) {
        r.no_abi_lo = to_u32(*a->get(0));
        r.no_abi_hi = to_u32(*a->get(1));
    }
    if (auto a = t["reg_helpers"].as_array()) {
        r.reg_helpers.clear();
        for (auto& v : *a)
            if (auto h = v.as_table())
                r.reg_helpers.push_back({to_u32(*h->get("base")),
                                         (*h)["kind"].value_or(std::string()),
                                         (*h)["op"].value_or(std::string())});
    }
    if (auto a = t["native_math"].as_array()) {
        r.native_math.clear();
        for (auto& v : *a)
            if (auto s = v.as_table()) r.native_math.push_back(parse_sig(*s));
    }
    if (auto s = t["frame_pacing"].as_table()) r.frame_pacing = parse_sig(*s);
    r.enable_frame_pacing = t["enable_frame_pacing"].value_or(r.enable_frame_pacing);
    r.enable_native_math = t["enable_native_math"].value_or(r.enable_native_math);
    const std::string nl = t["newline"].value_or(std::string("native"));
    if (nl == "lf") o.crlf = false;
    else if (nl == "crlf") o.crlf = true;
    else if (nl != "native") throw std::runtime_error("recipe: newline must be native, lf or crlf");
}

namespace {
// Runs fn(i) for i in [0, n) on `threads` workers.
template <class F>
void parallel_for(size_t n, int threads, F fn) {
    std::atomic<size_t> next{0};
    std::exception_ptr err;
    std::mutex m;
    auto worker = [&] {
        for (;;) {
            const size_t i = next.fetch_add(1);
            if (i >= n) return;
            try {
                fn(i);
            } catch (...) {
                std::lock_guard<std::mutex> g(m);
                if (!err) err = std::current_exception();
                next = n;
            }
        }
    };
    std::vector<std::thread> pool;
    for (int t = 1; t < threads && size_t(t) < n; ++t) pool.emplace_back(worker);
    worker();
    for (auto& th : pool) th.join();
    if (err) std::rethrow_exception(err);
}

bool output_name(const std::string& f) {
    return f.size() >= 11 && f.compare(0, 7, "output_") == 0 &&
           f.compare(f.size() - 4, 4, ".cpp") == 0;
}
}  // namespace

Stats run(const std::string& dir, const Recipe& r, const Options& o) {
    std::mutex cb_mutex;
    auto progress = [&](const char* stage, int done, int total, const std::string& msg) {
        if (!o.cb) return;
        std::lock_guard<std::mutex> g(cb_mutex);
        o.cb(o.user, stage, done, total, msg.c_str());
    };
    const int threads = o.threads > 0 ? o.threads
                                      : int(std::max(1u, std::thread::hardware_concurrency()));
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.is_regular_file() && output_name(e.path().filename().string()))
            names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    if (names.empty()) throw std::runtime_error("no output_*.cpp in " + dir);
    const fs::path main_path = fs::path(dir) / "main_output.cpp";

    std::vector<TextFile> files(names.size());
    TextFile main_file;
    main_file.name = "main_output.cpp";
    const int total = int(names.size());
    const bool timing = std::getenv("NWII_PP_TIMING") != nullptr;
    auto t0 = std::chrono::steady_clock::now();
    auto lap = [&](const char* what) {
        if (!timing) return;
        const auto t = std::chrono::steady_clock::now();
        std::fprintf(stderr, "[pp] %s: %.2f s\n", what, std::chrono::duration<double>(t - t0).count());
        t0 = t;
    };
    std::atomic<int> done{0};

    // Phase 1: load, gpr_locals, indirect_calls; per-file abi_reload scan.
    std::vector<std::set<std::string>> unsafe_parts(names.size());
    std::vector<Stats> stats(names.size());
    parallel_for(names.size(), threads, [&](size_t i) {
        TextFile& f = files[i];
        f.name = names[i];
        f.text = read_universal(fs::path(dir) / f.name);
        f.dirty |= pass_gpr_locals(f.text, r, stats[i]);
        f.dirty |= pass_indirect_calls(f.text, stats[i]);
        unsafe_parts[i] = abi_unsafe_functions(f.text);
        progress("postprocess", ++done, total * 2, f.name);
    });
    lap("phase 1 (load, gpr_locals, indirect_calls, abi scan)");
    main_file.text = read_universal(main_path);
    main_file.dirty |= main_indirect_calls(main_file.text);

    std::set<std::string> unsafe;
    for (auto& u : unsafe_parts) unsafe.insert(u.begin(), u.end());
    const auto targets = tail_targets(main_file.text);
    lap("main_output, targets");

    // Phase 2: the passes that follow.
    parallel_for(names.size(), threads, [&](size_t i) {
        TextFile& f = files[i];
        f.dirty |= pass_abi_reload(f.text, r, unsafe, stats[i]);
        f.dirty |= pass_lazy_flush(f.text, stats[i]);
        f.dirty |= pass_entry_fast(f.text, stats[i]);
        f.dirty |= pass_frame_pacing(f.text, r, stats[i]);
        f.dirty |= pass_native_math(f.text, r, stats[i]);
        f.dirty |= pass_tail_calls(f.text, targets, stats[i]);
        f.dirty |= pass_indirect_ic(f.text, stats[i]);
        progress("postprocess", ++done, total * 2, f.name);
    });
    lap("phase 2 (abi_reload .. indirect_ic)");
    main_file.dirty |= main_indirect_ic(main_file.text);

    Stats st;
    for (auto& s : stats) st.add(s);
    st.abi_unsafe = long(unsafe.size());

    std::atomic<int> written{0};
    files.push_back(std::move(main_file));
    parallel_for(files.size(), threads, [&](size_t i) {
        if (!files[i].dirty) return;
        write_text(fs::path(dir) / files[i].name, files[i].text, o.crlf);
        progress("write", ++written, int(files.size()), files[i].name);
    });
    lap("write");
    return st;
}

}  // namespace nwii::pp

extern "C" int nwii_postprocess(const char* export_dir, const char* recipe, int threads,
                                nwii_progress_cb cb, void* user) {
    using namespace nwii::pp;
    try {
        Recipe r;
        Options o;
        o.threads = threads;
        o.cb = cb;
        o.user = user;
        if (recipe && *recipe) load_recipe(recipe, r, o);
        run(export_dir ? export_dir : ".", r, o);
        return 0;
    } catch (const std::exception& e) {
        set_last_error(e.what());
        return 1;
    }
}

extern "C" const char* nwii_last_error(void) { return nwii::pp::last_error().c_str(); }
