// nwii_recompile(): the analyzer + recompiler as a library call (what the
// nwiirecomp CLI used to do in main()).
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <toml++/toml.hpp>

#include "analyzer/analyzer.h"
#include "loader/loader.h"
#include "nwii/nwii_tools.h"
#include "postprocess/postprocess.h"
#include "nwii/sha256.h"
#include "recompiler/recompiler.h"

namespace fs = std::filesystem;

namespace {

struct Reporter {
    nwii_progress_cb cb;
    void* user;
    void operator()(const char* stage, const std::string& msg, int done = 0, int total = 0) const {
        if (cb) cb(user, stage, done, total, msg.c_str());
    }
};

// Paths in a recipe: absolute, relative to the working directory (the
// original local/*.toml configs, run from the repository root), or relative
// to the recipe's own directory (recipes that travel with their data).
std::string resolve(const std::string& p, const fs::path& base) {
    if (p.empty()) return p;
    const fs::path path(p);
    if (path.is_absolute() || fs::exists(path)) return p;
    const fs::path alt = base / path;
    if (fs::exists(alt)) return alt.string();
    return p;
}

bool sha256_file(const fs::path& p, std::string& hex) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    nwii::Sha256 h;
    std::vector<char> buf(1 << 16);
    while (f) {
        f.read(buf.data(), std::streamsize(buf.size()));
        h.update(buf.data(), size_t(f.gcount()));
    }
    hex = h.hex();
    return true;
}

std::string hex32(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "%x", v);
    return b;
}

int fail(const Reporter& rep, const std::string& msg) {
    nwii::pp::set_last_error(msg);
    rep("error", msg);
    return 1;
}

}  // namespace

extern "C" int nwii_recompile(const char* recipe_path, const char* game_dir_arg,
                              const char* out_dir_arg, nwii_progress_cb cb, void* user) {
    const Reporter rep{cb, user};
    const std::string config_path = recipe_path ? recipe_path : "recomp_config.toml";
    try {
        nwii::recomp::RecompilerConfig config;
        toml::table tbl;
        try {
            tbl = toml::parse_file(config_path);
        } catch (const toml::parse_error&) {
            return fail(rep, "Config file " + config_path + " not found or invalid.");
        }
        const fs::path base = fs::path(config_path).parent_path();
        config.project_name = tbl["project_name"].value_or("RecompiledGame");
        config.input_game_dir = tbl["input_game_dir"].value_or(".");
        config.output_dir = tbl["output_dir"].value_or("export");
        config.runtime_source_dir = tbl["runtime_source_dir"].value_or("../nWiiRuntime");
        config.symbols_csv = resolve(tbl["symbols_csv"].value_or(""), base);
        config.split_output = tbl["split_output"].value_or(false);
        config.instructions_per_file = tbl["instructions_per_file"].value_or(20000);
        config.copy_runtime = tbl["copy_runtime"].value_or(true);
        if (game_dir_arg && *game_dir_arg) config.input_game_dir = game_dir_arg;
        if (out_dir_arg && *out_dir_arg) config.output_dir = out_dir_arg;

        if (auto hooks = tbl["hle_hooks"].as_table()) {
            for (const auto& [key, val] : *hooks) {
                uint32_t addr = (uint32_t)std::stoul(std::string(key.str()), nullptr, 16);
                std::string name = val.value_or(std::string());
                if (addr != 0 && !name.empty()) config.hle_hooks[addr] = name;
            }
            rep("config", "Loaded " + std::to_string(config.hle_hooks.size()) +
                              " HLE hooks from config.");
        }
        if (auto arr = tbl["rel_aot"].as_array()) {
            for (auto& node : *arr) {
                if (auto t = node.as_table()) {
                    nwii::recomp::RecompilerConfig::RelAot r;
                    r.path = (*t)["path"].value_or(std::string());
                    // 0x8051de60 overflows a signed 32-bit int, so read the
                    // bases as int64 before narrowing or value_or returns 0.
                    r.module_base = (uint32_t)(*t)["module_base"].value_or((int64_t)0);
                    r.bss_base = (uint32_t)(*t)["bss_base"].value_or((int64_t)0);
                    if (!r.path.empty() && r.module_base) config.rel_aot.push_back(r);
                }
            }
            rep("config", "Loaded " + std::to_string(config.rel_aot.size()) +
                              " REL(s) for AOT recompilation.");
        }
        rep("config", "Loaded config from " + config_path);

        // The user's files must be the ones the recipe was made for.
        if (auto v = tbl["verify"].as_table()) {
            int i = 0;
            const int n = int(v->size());
            for (const auto& [key, val] : *v) {
                const std::string rel(key.str());
                const std::string want = val.value_or(std::string());
                std::string got;
                const fs::path p = fs::path(config.input_game_dir) / rel;
                rep("verify", "Checking " + rel, ++i, n);
                if (!sha256_file(p, got)) return fail(rep, "Missing game file: " + p.string());
                if (got != want)
                    return fail(rep, "Unexpected " + rel + " (SHA-256 " + got + "): not the game revision this recipe is for.");
            }
        }

        rep("load", "NWiiRecomp: loading game from " + config.input_game_dir);
        nwii::loader::Executable exec;
        if (!exec.load_unpacked_game(config.input_game_dir))
            return fail(rep, "Failed to load executable.");
        rep("load", "Successfully loaded DOL.");
        rep("load", "Entry point: 0x" + hex32((uint32_t)exec.entry_point));
        rep("load", "Sections loaded: " + std::to_string(exec.sections.size()));

        for (const auto& r : config.rel_aot) {
            std::string p = r.path;
            if (!p.empty() && p[0] != '/') p = config.input_game_dir + "/" + p;
            if (exec.load_rel(p, r.module_base, r.bss_base))
                rep("load", "[REL] AOT-loaded " + p + " @0x" + hex32(r.module_base) + " bss 0x" +
                                hex32(r.bss_base));
            else
                rep("load", "[REL] failed to load " + p);
        }

        nwii::recomp::SymbolTable symbols;
        bool has_symbols = false;
        std::vector<uint32_t> symbol_addresses;
        if (!config.symbols_csv.empty()) {
            rep("symbols", "Loading symbols from " + config.symbols_csv + "...");
            if (symbols.load_csv(config.symbols_csv)) {
                rep("symbols", "Symbols loaded successfully.");
                has_symbols = true;
                for (const auto& [addr, name] : symbols.get_all_symbols())
                    symbol_addresses.push_back(addr);
            } else {
                rep("symbols", "Failed to load symbols.");
            }
        }

        rep("analyze", "Running Code Analyzer...");
        nwii::analyzer::Analyzer analyzer(exec);
        analyzer.analyze(symbol_addresses);
        const auto& functions = analyzer.get_functions();
        rep("analyze", "Analysis complete. Discovered " + std::to_string(functions.size()) +
                           " functions.");

        // Optional Dolphin signature database (totaldb.dsy): recovers SDK names.
        const std::string sigdb_path = resolve(tbl["sdk_sigdb"].value_or(std::string()), base);
        std::string sdk_report;
        if (!sigdb_path.empty()) {
            rep("sigdb", "Applying " + sigdb_path);
            if (analyzer.apply_signature_db(sigdb_path) > 0) {
                sdk_report = "Name,Location,Size\n";
                char line[192];
                for (const auto& [addr, func] : functions) {
                    if (func.sdk_name.empty()) continue;
                    uint32_t size = (uint32_t)func.instructions.size() * 4;
                    std::snprintf(line, sizeof(line), "\"%s\",%08X,%u\n", func.sdk_name.c_str(),
                                  addr, size);
                    sdk_report += line;
                    std::string ident = func.sdk_name;
                    for (char& c : ident)
                        if (!std::isalnum((unsigned char)c) && c != '_') c = '_';
                    char suffix[16];
                    std::snprintf(suffix, sizeof(suffix), "_%08X", addr);
                    symbols.add_symbol(addr, ident + suffix);
                }
                has_symbols = true;
            }
        }

        rep("emit", "Generating CMake Project...");
        nwii::recomp::Recompiler recompiler(analyzer, has_symbols ? &symbols : nullptr, config);
        if (!recompiler.generate_cmake_project(exec.entry_point))
            return fail(rep, "Failed to export project.");
        rep("emit", "Successfully exported standalone project to '" + config.output_dir +
                        "' directory!");
        if (!sdk_report.empty()) {
            std::ofstream report(config.output_dir + "/sdk_symbols.csv");
            report << sdk_report;
            rep("emit", "SDK symbol report: " + config.output_dir + "/sdk_symbols.csv");
        }
        return 0;
    } catch (const std::exception& e) {
        return fail(rep, std::string("nwii_recompile: ") + e.what());
    }
}
