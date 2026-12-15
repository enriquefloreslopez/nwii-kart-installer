#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace nwii::install {

struct InstallProgress {
    uint64_t done_bytes = 0;
    uint64_t total_bytes = 0;
    uint32_t done_files = 0;
    uint32_t total_files = 0;
    std::string current;
};

// Extracts the game partition of an RVZ image into out_dir with the layout
// the runtime reads: sys/{boot.bin,bi2.bin,apploader.img,fst.bin,main.dol},
// tmd.bin and files/. Work happens in out_dir + ".partial", renamed at the
// end, so an interrupted install never looks complete. The progress callback
// may return false to cancel.
bool install_rvz(const std::string& rvz_path, const std::string& out_dir,
                 const std::function<bool(const InstallProgress&)>& progress,
                 std::string& error);

// Same, from an .rvz or an encrypted .iso (then keys_path: the user's
// BootMii keys.bin). The kind is sniffed from the file, so image may be a
// /proc/self/fd/N path.
bool install_image(const std::string& image, const std::string& keys_path, const std::string& out_dir,
                   const std::function<bool(const InstallProgress&)>& progress, std::string& error);

struct DiscInfo {
    std::string game_id;     // "RMCE01"
    std::string title;       // from the disc header
    std::string dol_sha256;  // of the game partition's main.dol
};
// Quick check of an image (reads headers and main.dol only, ~3 MB).
bool probe_image(const std::string& image, const std::string& keys_path, DiscInfo& info, std::string& error);

}
