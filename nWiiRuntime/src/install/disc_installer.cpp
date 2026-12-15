#include "disc_installer.h"
#include "iso_reader.h"
#include "rvz_reader.h"
#include "../hle/sha256.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <memory>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;

namespace nwii::install {

namespace {

uint32_t be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

bool write_file(const fs::path& path, const std::vector<uint8_t>& data) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
    return bool(out);
}

struct FstFile {
    std::string path;
    uint64_t offset;
    uint32_t size;
};

// Walks the FST: entry 0 is the root, directories give the index after their
// last child, names come from the string table after the entries.
bool parse_fst(const std::vector<uint8_t>& fst, std::vector<FstFile>& files,
               std::vector<std::string>& dirs) {
    if (fst.size() < 12) return false;
    const uint32_t count = be32(&fst[8]);
    const size_t strings = size_t(count) * 12;
    if (count == 0 || strings > fst.size()) return false;
    struct Dir { uint32_t end; std::string path; };
    std::vector<Dir> stack{{count, ""}};
    for (uint32_t i = 1; i < count; ++i) {
        while (stack.size() > 1 && i >= stack.back().end) stack.pop_back();
        const uint8_t* e = &fst[size_t(i) * 12];
        const uint32_t name_off = be32(e) & 0x00FFFFFF;
        if (strings + name_off >= fst.size()) return false;
        const char* name = reinterpret_cast<const char*>(&fst[strings + name_off]);
        const size_t max_len = fst.size() - strings - name_off;
        const std::string path = stack.back().path + std::string(name, strnlen(name, max_len));
        if (e[0] != 0) {
            dirs.push_back(path);
            stack.push_back({be32(e + 8), path + "/"});
        } else {
            files.push_back({path, uint64_t(be32(e + 4)) << 2, be32(e + 8)});
        }
    }
    return true;
}


// The two image kinds behind one interface: raw disc bytes and the game
// partition's decrypted data.
struct Disc {
    virtual ~Disc() = default;
    virtual const uint8_t* header() const = 0;
    virtual bool raw(uint64_t offset, uint32_t size, uint8_t* out) = 0;
    virtual bool select(uint64_t partition, uint64_t data_offset, std::string& error) = 0;
    virtual bool part(uint64_t offset, uint32_t size, uint8_t* out) = 0;
};

struct RvzDisc : Disc {
    RvzReader r;
    int index = -1;
    const uint8_t* header() const override { return r.disc_header(); }
    bool raw(uint64_t o, uint32_t n, uint8_t* out) override { return r.read_raw(o, n, out); }
    bool select(uint64_t partition, uint64_t data_offset, std::string& error) override {
        index = r.partition_at(partition + data_offset);
        if (index < 0) { error = "game partition data not found"; return false; }
        return true;
    }
    bool part(uint64_t o, uint32_t n, uint8_t* out) override {
        return index >= 0 && r.read_partition(size_t(index), o, n, out);
    }
};

struct IsoDisc : Disc {
    IsoReader r;
    const uint8_t* header() const override { return r.disc_header(); }
    bool raw(uint64_t o, uint32_t n, uint8_t* out) override { return r.read_raw(o, n, out); }
    bool select(uint64_t partition, uint64_t data_offset, std::string& error) override {
        return r.select_partition(partition, data_offset, error);
    }
    bool part(uint64_t o, uint32_t n, uint8_t* out) override { return r.read_partition(o, n, out); }
};

bool ends_with_ci(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower((unsigned char)s[s.size() - n + i]) != suffix[i]) return false;
    return true;
}

std::unique_ptr<Disc> open_disc(const std::string& path, const std::string& keys, std::string& error) {
    // Sniff the magic: SAF paths (/proc/self/fd/N) have no extension.
    uint8_t magic[4] = {};
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        if (std::fread(magic, 1, 4, f) != 4) std::memset(magic, 0, 4);
        std::fclose(f);
    } else {
        error = "cannot open image";
        return nullptr;
    }
    if (std::memcmp(magic, "RVZ\x01", 4) == 0 || ends_with_ci(path, ".rvz")) {
        auto d = std::make_unique<RvzDisc>();
        if (!d->r.open(path, error)) return nullptr;
        if (!d->r.is_wii()) { error = "not a Wii disc"; return nullptr; }
        return d;
    }
    if (keys.empty()) { error = "an .iso needs keys.bin"; return nullptr; }
    auto d = std::make_unique<IsoDisc>();
    if (!d->r.open(path, keys, error)) return nullptr;
    return d;
}

// Locates the game partition and reads the system files.
struct SysFiles {
    std::vector<uint8_t> tmd, boot, bi2, apploader, dol, fst;
};
bool read_sys(Disc& disc, SysFiles& s, bool everything, std::string& error) {
    // Partition table at 0x40000: four groups of (count, offset >> 2); the
    // game data partition has type 0.
    uint8_t groups[32];
    if (!disc.raw(0x40000, sizeof(groups), groups)) { error = "partition groups"; return false; }
    uint64_t game_partition = 0;
    for (int g = 0; g < 4 && !game_partition; ++g) {
        const uint32_t count = be32(groups + g * 8);
        const uint64_t table = uint64_t(be32(groups + g * 8 + 4)) << 2;
        for (uint32_t i = 0; i < count && i < 16; ++i) {
            uint8_t entry[8];
            if (!disc.raw(table + i * 8, 8, entry)) { error = "partition entry"; return false; }
            if (be32(entry + 4) == 0) { game_partition = uint64_t(be32(entry)) << 2; break; }
        }
    }
    if (!game_partition) { error = "no game partition"; return false; }

    uint8_t header[0x2C0];
    if (!disc.raw(game_partition, sizeof(header), header)) { error = "partition header"; return false; }
    const uint32_t tmd_size = be32(header + 0x2A4);
    const uint64_t tmd_offset = uint64_t(be32(header + 0x2A8)) << 2;
    const uint64_t data_offset = uint64_t(be32(header + 0x2B8)) << 2;
    if (!disc.select(game_partition, data_offset, error)) return false;

    auto read = [&](uint64_t offset, uint32_t size, std::vector<uint8_t>& out) {
        out.resize(size);
        return disc.part(offset, size, out.data());
    };
    std::vector<uint8_t> apploader_head, dol_head;
    s.tmd.resize(tmd_size);
    if (!tmd_size || tmd_size > 0x10000 || !disc.raw(game_partition + tmd_offset, tmd_size, s.tmd.data()) ||
        !read(0, 0x440, s.boot) || !read(0x440, 0x2000, s.bi2) || !read(0x2440, 0x20, apploader_head)) {
        error = "disc headers";
        return false;
    }
    const uint32_t apploader_size = 0x20 + be32(&apploader_head[0x14]) + be32(&apploader_head[0x18]);
    const uint64_t dol_offset = uint64_t(be32(&s.boot[0x420])) << 2;
    const uint64_t fst_offset = uint64_t(be32(&s.boot[0x424])) << 2;
    const uint32_t fst_size = be32(&s.boot[0x428]) << 2;
    if (!read(dol_offset, 0x100, dol_head)) { error = "main.dol"; return false; }
    uint32_t dol_size = 0x100;
    for (int i = 0; i < 18; ++i)
        dol_size = std::max(dol_size, be32(&dol_head[i * 4]) + be32(&dol_head[0x90 + i * 4]));
    if (dol_size > (64u << 20) || !read(dol_offset, dol_size, s.dol)) { error = "main.dol"; return false; }
    if (!everything) return true;
    if (!read(0x2440, apploader_size, s.apploader) || fst_size > (64u << 20) || !read(fst_offset, fst_size, s.fst)) {
        error = "apploader or FST";
        return false;
    }
    return true;
}

bool install_disc(Disc& disc, const std::string& out_dir,
                  const std::function<bool(const InstallProgress&)>& progress, std::string& error) {
    SysFiles sys;
    if (!read_sys(disc, sys, true, error)) return false;

    const fs::path final_dir(out_dir);
    const fs::path work = final_dir.string() + ".partial";
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(work / "sys", ec);

    std::vector<FstFile> files;
    std::vector<std::string> dirs;
    if (!parse_fst(sys.fst, files, dirs)) { error = "bad FST"; return false; }

    InstallProgress state;
    state.total_files = uint32_t(files.size());
    for (const auto& f : files) state.total_bytes += f.size;
    const auto space = fs::space(work.parent_path(), ec);
    if (!ec && space.available < state.total_bytes + (64ull << 20)) {
        error = "not enough free space: need " + std::to_string((state.total_bytes >> 20) + 64) +
                " MB, have " + std::to_string(space.available >> 20) + " MB";
        return false;
    }

    if (!write_file(work / "tmd.bin", sys.tmd) || !write_file(work / "sys" / "boot.bin", sys.boot) ||
        !write_file(work / "sys" / "bi2.bin", sys.bi2) ||
        !write_file(work / "sys" / "apploader.img", sys.apploader) ||
        !write_file(work / "sys" / "fst.bin", sys.fst) || !write_file(work / "sys" / "main.dol", sys.dol)) {
        error = "cannot write system files";
        return false;
    }
    for (const auto& d : dirs) fs::create_directories(work / "files" / d, ec);

    constexpr uint32_t kBlock = 1u << 20;
    std::vector<uint8_t> buffer(kBlock);
    for (const auto& f : files) {
        state.current = f.path;
        std::ofstream out(work / "files" / f.path, std::ios::binary | std::ios::trunc);
        if (!out) { error = "cannot create " + f.path; return false; }
        for (uint32_t done = 0; done < f.size;) {
            const uint32_t n = std::min(kBlock, f.size - done);
            if (!disc.part(f.offset + done, n, buffer.data())) {
                error = "read error in " + f.path;
                return false;
            }
            out.write(reinterpret_cast<const char*>(buffer.data()), n);
            done += n;
            state.done_bytes += n;
            if (progress && !progress(state)) { error = "cancelled"; return false; }
        }
        if (!out) { error = "write error in " + f.path; return false; }
        ++state.done_files;
        if (progress && !progress(state)) { error = "cancelled"; return false; }
    }

    fs::remove_all(final_dir, ec);
    fs::rename(work, final_dir, ec);
    if (ec) { error = "cannot finish install: " + ec.message(); return false; }
    return true;
}

}  // namespace

bool install_rvz(const std::string& rvz_path, const std::string& out_dir,
                 const std::function<bool(const InstallProgress&)>& progress,
                 std::string& error) {
    RvzDisc disc;
    if (!disc.r.open(rvz_path, error)) return false;
    if (!disc.r.is_wii()) { error = "not a Wii disc"; return false; }
    return install_disc(disc, out_dir, progress, error);
}

bool install_image(const std::string& image, const std::string& keys, const std::string& out_dir,
                   const std::function<bool(const InstallProgress&)>& progress, std::string& error) {
    auto disc = open_disc(image, keys, error);
    return disc && install_disc(*disc, out_dir, progress, error);
}

bool probe_image(const std::string& image, const std::string& keys, DiscInfo& info, std::string& error) {
    auto disc = open_disc(image, keys, error);
    if (!disc) return false;
    info.game_id.assign(reinterpret_cast<const char*>(disc->header()), 6);
    const char* title = reinterpret_cast<const char*>(disc->header()) + 0x20;
    info.title.assign(title, strnlen(title, 0x60));
    SysFiles sys;
    if (!read_sys(*disc, sys, false, error)) return false;
    nwii::Sha256 h;
    h.update(sys.dol.data(), sys.dol.size());
    info.dol_sha256 = h.hex();
    return true;
}

}
