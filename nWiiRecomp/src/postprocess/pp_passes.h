// The nine post-export passes (C++ port of nWiiRecomp/tools/*.py). Each pass
// works on one file's text ("\n" line ends, as Python's read_text gives it)
// and returns true when it changed the file (Python wrote it back).
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace nwii::pp {

// Game-specific settings of the passes. Defaults are the values the Python
// passes have built in (Mario Kart Wii RMCE01); a recipe file overrides them.
// No instruction words of the game: signatures are SHA-256 digests of the
// matched window (big-endian words, wildcard positions as zero).
struct Signature {
    std::string native;          // native_math: runtime function name
    int length = 0;              // words in the window
    std::vector<int> wildcards;  // positions not hashed (game-specific addresses)
    std::string sha256;          // lowercase hex
};

struct Recipe {
    // gpr_locals: register files kept in locals in non-leaf functions too
    // (GPR_LOCALS_FILES) and GPR_LOCALS_ALL.
    std::set<std::string> gpr_locals_files = {"cr"};
    bool gpr_locals_all = false;
    // gpr_locals: _savefpr/_restfpr/_savegpr/_restgpr entry blocks in main.dol.
    struct RegHelper {
        uint32_t base;
        std::string kind;  // "fpr" | "gpr"
        std::string op;    // "save" | "rest"
    };
    std::vector<RegHelper> reg_helpers = {
        {0x80020974, "fpr", "save"}, {0x800209C0, "fpr", "rest"},
        {0x80020A0C, "gpr", "save"}, {0x80020A58, "gpr", "rest"}};
    // abi_reload: call targets that do not follow the ABI (register helpers).
    uint32_t no_abi_lo = 0x80020990, no_abi_hi = 0x80020AA4;
    // native_math routines, tried in order.
    std::vector<Signature> native_math = {
        {"nw_native_PSMTXConcat", 14, {4, 7},
         "6d1439a7f57cf834f8c89036ee3a749208738dc728d622459e16ecdbdbad5ced"},
        {"nw_native_PSMTXCopy", 13, {},
         "16a1071dcfbc5fc2775a7b929ee6903ac5ab4d946af9119d57f5c8b823f41df1"},
        {"nw_native_PSMTXMultVec", 11, {},
         "4765bd595288f1ac42c77f118154f934bc1ffb61bbcf17cc011db429bd9c7dfb"},
        {"nw_native_PSMTXIdentity", 11, {0, 1},
         "daf477ec23981e1b069cd5af744a4886c2f0951a5bd9ed7e970af97595a48e7a"},
        {"nw_native_AXFXReverbProcess", 14, {4},
         "e157dc4b9590f56496592f021ffe55f4ad59cbeb8c950997f2db3f0f0ec8e8b2"}};
    // frame_pacing: the beginFrame wait loop. Word 4 is a `bl` (wildcard,
    // checked to be opcode 18), word 3 the loop head, word 5 the code after
    // the call.
    Signature frame_pacing = {"", 9, {4},
                              "8842d27b0cc07f0e4e86a1294a457487776de2394e078446d9ef89237245d0c7"};
    bool enable_frame_pacing = true;
    bool enable_native_math = true;
};

// A file of the export held in memory.
struct TextFile {
    std::string name;  // file name, e.g. "output_12.cpp"
    std::string text;  // "\n" line ends
    bool dirty = false;
};

struct Stats {
    long gpr_done = 0, gpr_skip = 0, bctrl = 0, abi_sites = 0, lazy_sites = 0, lazy_saved = 0,
         entry_sw = 0, entry_tr = 0, entry_ram = 0, frame = 0, native = 0, tail_d = 0,
         tail_i = 0, ic = 0, abi_unsafe = 0;
    void add(const Stats& o);
};

// Per output_*.cpp file.
bool pass_gpr_locals(std::string& text, const Recipe& r, Stats& st);
bool pass_indirect_calls(std::string& text, Stats& st);
std::set<std::string> abi_unsafe_functions(const std::string& text);
bool pass_abi_reload(std::string& text, const Recipe& r, const std::set<std::string>& unsafe,
                     Stats& st);
bool pass_lazy_flush(std::string& text, Stats& st);
bool pass_entry_fast(std::string& text, Stats& st);
bool pass_frame_pacing(std::string& text, const Recipe& r, Stats& st);
bool pass_native_math(std::string& text, const Recipe& r, Stats& st);
struct TailTarget {
    std::string name;
    bool returns_to_lr;
};
std::map<std::string, TailTarget> tail_targets(const std::string& main_src);
bool pass_tail_calls(std::string& text, const std::map<std::string, TailTarget>& targets,
                     Stats& st);
bool pass_indirect_ic(std::string& text, Stats& st);
// main_output.cpp
bool main_indirect_calls(std::string& text);
bool main_indirect_ic(std::string& text);

}  // namespace nwii::pp
