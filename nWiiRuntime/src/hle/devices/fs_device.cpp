#include "runtime/devices.h"
#include <iostream>
#include <vector>
#include <string>
#include <cstring>
#include <algorithm>
#include <set>
#ifdef __ANDROID__
#include <SDL.h>
#include <filesystem>
#include <fstream>
#endif

namespace nwii::runtime::devices {

struct VNandFile {
    std::string path;
    std::vector<uint8_t> data;
};

static std::vector<VNandFile> g_vnand_files;
static std::set<std::string> g_vnand_dirs;
static bool g_vnand_init = false;
static constexpr int FS_INVALID_TYPE = -102;
static constexpr int FS_EXISTS = -105;
static constexpr int FS_BUSY = -118;
static constexpr int FS_IO_ERROR = -114;

#ifdef __ANDROID__
static std::string g_title_data_path;
static std::filesystem::path g_save_location;

static bool valid_save_name(const std::string& name) {
    return !name.empty() && name.size() <= 12 && name != "." && name != ".." &&
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
            == std::string::npos;
}

static std::filesystem::path save_path(const std::string& path) {
    if (g_save_location.empty() || path.compare(0, g_title_data_path.size(), g_title_data_path) != 0)
        return {};
    const auto name = path.substr(g_title_data_path.size());
    return valid_save_name(name) ? g_save_location / name : std::filesystem::path{};
}

static bool store_save(const std::string& path, const std::vector<uint8_t>& data) {
    const auto file = save_path(path);
    if (file.empty()) return true;
    std::error_code error;
    std::filesystem::create_directories(g_save_location, error);
    if (error) return false;
    const auto temporary = file.string() + ".tmp";
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(data.data()), data.size());
    output.close();
    if (!output) return false;
    std::filesystem::rename(temporary, file, error);
    if (error) return false;
    std::cout << "[FS] Stored " << path << " (" << data.size() << " bytes)\n";
    return true;
}

static bool remove_save(const std::string& path) {
    const auto file = save_path(path);
    if (file.empty()) return true;
    std::error_code error;
    std::filesystem::remove(file, error);
    return !error;
}

static bool rename_save(const VNandFile& source, const std::string& destination) {
    const auto from = save_path(source.path);
    const auto to = save_path(destination);
    if (to.empty()) return remove_save(source.path);
    if (!from.empty()) {
        std::error_code error;
        if (std::filesystem::exists(from, error)) {
            std::filesystem::rename(from, to, error);
            return !error;
        }
        if (error) return false;
    }
    return store_save(destination, source.data);
}

static void load_saves(const std::string& path) {
    const char* storage = SDL_AndroidGetInternalStoragePath();
    if (!storage) return;
    g_title_data_path = path + "/";
    g_save_location = std::filesystem::path(storage) / "nand" / path.substr(1);
    std::error_code error;
    for (std::filesystem::directory_iterator it(g_save_location, error), end;
         !error && it != end; it.increment(error)) {
        const auto name = it->path().filename().string();
        if (!valid_save_name(name) || !it->is_regular_file(error)) continue;
        const auto size = it->file_size(error);
        if (error || size > 64 * 1024 * 1024) continue;
        std::ifstream input(it->path(), std::ios::binary);
        std::vector<uint8_t> data(size);
        if (input.read(reinterpret_cast<char*>(data.data()), size)) {
            std::cout << "[FS] Loaded " << g_title_data_path << name << '\n';
            g_vnand_files.push_back({g_title_data_path + name, std::move(data)});
        }
    }
}
#endif

static std::string parent_path(const std::string& path) {
    const auto separator = path.rfind('/');
    if (separator == std::string::npos) return {};
    return separator == 0 ? "/" : path.substr(0, separator);
}

static void add_directory(std::string path) {
    while (g_vnand_dirs.insert(path).second && path != "/")
        path = parent_path(path);
}

static std::string read_path(CPUContext& ctx, uint32_t addr) {
    std::string path;
    for (uint32_t i = 0; i < 64; ++i) {
        const auto ch = static_cast<char>(ctx.mmu.read8(addr + i));
        if (!ch) return path;
        path += ch;
    }
    return {};
}

static int find_file(const std::string& path) {
    if (path.empty()) return -1;
    const auto it = std::find_if(g_vnand_files.begin(), g_vnand_files.end(),
                                 [&](const auto& file) { return file.path == path; });
    return it == g_vnand_files.end() ? -1 : static_cast<int>(it - g_vnand_files.begin());
}

// SYSCONF in the console's format: "SCv0", item count, item offsets (plus
// the end offset), items, and "SCed" at the end of the 16 KB file. Each item
// starts with (type << 5) | (name length - 1), then the name and the value.
// Only byte items are needed here.
static std::vector<uint8_t> make_sysconf() {
    struct Item { const char* name; uint8_t value; };
    static const Item items[] = {
        {"IPL.AR", 1},  // widescreen 16:9: the tablet's screen is wide
        {"IPL.LNG", 4}, // Spanish (the USA disc also has English and French)
        {"IPL.SND", 1}, // stereo
        {"IPL.PGS", 1}, // progressive scan
        {"IPL.E60", 1}, // 60 Hz
    };
    constexpr uint8_t kByteType = 3;
    const size_t count = sizeof(items) / sizeof(items[0]);
    std::vector<uint8_t> sc(0x4000, 0);
    std::memcpy(sc.data(), "SCv0", 4);
    sc[4] = uint8_t(count >> 8);
    sc[5] = uint8_t(count);
    size_t off = 6 + (count + 1) * 2;
    for (size_t i = 0; i <= count; ++i) {
        sc[6 + i * 2] = uint8_t(off >> 8);
        sc[7 + i * 2] = uint8_t(off);
        if (i == count) break;
        const size_t len = std::strlen(items[i].name);
        sc[off++] = uint8_t((kByteType << 5) | (len - 1));
        std::memcpy(&sc[off], items[i].name, len);
        off += len;
        sc[off++] = items[i].value;
    }
    std::memcpy(&sc[0x4000 - 4], "SCed", 4);
    return sc;
}

static std::vector<uint8_t> make_setting_txt() {
    const char* txt =
        "AREA=USA\r\n"
        "MODEL=RVL-001\r\n"
        "DVD=0\r\n"
        "MPCH=0x7FFE\r\n"
        "CODE=0\r\n"
        "SERNO=123456789\r\n"
        "VIDEO=NTSC\r\n"
        "GAME=US\r\n";
    return std::vector<uint8_t>(txt, txt + strlen(txt));
}

// Default WiiConnect24 configuration, laid out like Dolphin's NWC24Config
// reset: 'WcCf', version 8, no ID, the stock URLs and a word-sum checksum.
// The NWC24 library panics ("NWC24Config.c ... stopped.") without it.
static std::vector<uint8_t> make_nwc24_config() {
    std::vector<uint8_t> cfg(0x400, 0);
    auto put32 = [&](size_t offset, uint32_t value) {
        for (int i = 0; i < 4; ++i)
            cfg[offset + i] = static_cast<uint8_t>(value >> (24 - 8 * i));
    };
    auto put_text = [&](size_t offset, const char* text) {
        std::memcpy(&cfg[offset], text, std::strlen(text));
    };
    put32(0x00, 0x57634366);
    put32(0x04, 8);
    put_text(0x18, "@wii.com");
    const char* urls[] = {
        "https://amw.wc24.wii.com/cgi-bin/account.cgi",
        "http://rcw.wc24.wii.com/cgi-bin/check.cgi",
        "http://mtw.wc24.wii.com/cgi-bin/receive.cgi",
        "http://mtw.wc24.wii.com/cgi-bin/delete.cgi",
        "http://mtw.wc24.wii.com/cgi-bin/send.cgi",
    };
    for (size_t i = 0; i < 5; ++i)
        put_text(0x9C + i * 0x80, urls[i]);
    uint32_t checksum = 0;
    for (size_t offset = 0; offset < 0x3FC; offset += 4)
        checksum += (uint32_t{cfg[offset]} << 24) | (uint32_t{cfg[offset + 1]} << 16) |
                    (uint32_t{cfg[offset + 2]} << 8) | cfg[offset + 3];
    put32(0x3FC, checksum);
    return cfg;
}

static void vnand_init() {
    if (g_vnand_init) return;
    g_vnand_init = true;
    g_vnand_files.push_back({"/shared2/sys/SYSCONF", make_sysconf()});
    g_vnand_files.push_back({"/shared2/wc24/nwc24msg.cfg", make_nwc24_config()});
    g_vnand_files.push_back({"/shared2/wc24/nwc24msg.cbk", make_nwc24_config()});
    g_vnand_files.push_back({"/title/00000001/00000002/data/setting.txt", make_setting_txt()});
    g_vnand_files.push_back({"/title/00000001/00000002/data/play_rec.dat", std::vector<uint8_t>(0x20, 0)});
    g_vnand_files.push_back({"/shared2/test2/dvderror.dat", std::vector<uint8_t>(4, 0)});
    for (const auto& file : g_vnand_files)
        add_directory(parent_path(file.path));
    add_directory("/shared2/menu/FaceLib");
    for (const char* path : {"/import", "/meta", "/shared1", "/sys", "/ticket", "/tmp"})
        add_directory(path);
    const auto title = disc_title_id();
    const auto path = title_data_path(title >> 32, static_cast<uint32_t>(title));
    add_directory(path);
#ifdef __ANDROID__
    load_saves(path);
#endif
}

static constexpr int VNAND_FD_BASE = 20;
static constexpr int VNAND_FD_MAX  = 8;
struct VNandHandle {
    int file_idx = -1;
    uint32_t pos = 0;
    bool open = false;
    bool dirty = false;
};
static VNandHandle g_vnand_handles[VNAND_FD_MAX];

class FSDevice : public IDevice {
public:
    int32_t ioctl(CPUContext& ctx, const IpcRequest& req) override {
        vnand_init();
        constexpr uint32_t path_size = 64;
        constexpr uint32_t create_path_offset = 6;
        constexpr uint32_t create_params_size = 74;

        if (req.ioctl_cmd == 11) {
            const uint32_t slot = req.fd - VNAND_FD_BASE;
            if (slot >= VNAND_FD_MAX || !g_vnand_handles[slot].open ||
                !req.out_buf || req.out_size < 8)
                return IPC_EINVAL;
            const auto& handle = g_vnand_handles[slot];
            ctx.mmu.write32(req.out_buf, g_vnand_files[handle.file_idx].data.size());
            ctx.mmu.write32(req.out_buf + 4, handle.pos);
            return IPC_OK;
        }

        if (req.ioctl_cmd == 3 || req.ioctl_cmd == 9) {
            if (!req.in_buf || req.in_size < create_params_size)
                return IPC_EINVAL;
            const auto path = read_path(ctx, req.in_buf + create_path_offset);
            if (!g_vnand_dirs.count(parent_path(path))) return IPC_ENOENT;
            if (g_vnand_dirs.count(path) || find_file(path) >= 0) return FS_EXISTS;
            if (req.ioctl_cmd == 3)
                g_vnand_dirs.insert(path);
            else
                g_vnand_files.push_back({path, {}});
            std::cout << "[FS] Created " << path << '\n';
            return IPC_OK;
        }

        if (req.ioctl_cmd == 7 || req.ioctl_cmd == 8) {
            const bool rename = req.ioctl_cmd == 8;
            if (!req.in_buf || req.in_size < (rename ? 2 * path_size : path_size))
                return IPC_EINVAL;
            const auto path = read_path(ctx, req.in_buf);
            const int index = find_file(path);
            if (index < 0) return IPC_ENOENT;

            const auto destination = rename ? read_path(ctx, req.in_buf + path_size) : "";
            if (rename) {
                if (!g_vnand_dirs.count(parent_path(destination))) return IPC_ENOENT;
                if (g_vnand_dirs.count(destination)) return FS_EXISTS;
                if (destination == path) return IPC_OK;
            }
            const int replaced = rename ? find_file(destination) : index;
            if (replaced >= 0) {
                for (const auto& handle : g_vnand_handles) {
                    if (handle.open && handle.file_idx == replaced) return FS_BUSY;
                }
            }
#ifdef __ANDROID__
            const bool stored = rename ? rename_save(g_vnand_files[index], destination)
                                       : remove_save(path);
            if (!stored)
                return FS_IO_ERROR;
#endif
            if (replaced >= 0)
                g_vnand_files[replaced] = {};
            if (rename) g_vnand_files[index].path = destination;
            return IPC_OK;
        }
        return IDevice::ioctl(ctx, req);
    }

    int32_t ioctlv(CPUContext& ctx, const IpcRequest& req) override {
        if (req.ioctl_cmd != 4 && req.ioctl_cmd != 12)
            return IDevice::ioctlv(ctx, req);
        const bool usage = req.ioctl_cmd == 12;
        const bool list = !usage && req.arg_cnt_in == 2;
        const uint32_t inputs = list ? 2 : 1;
        const uint32_t outputs = (usage || list) ? 2 : 1;
        if (req.arg_cnt_in != inputs || req.arg_cnt_out != outputs ||
            req.ioctlv_vecs.size() != inputs + outputs)
            return IPC_EINVAL;
        const auto& vectors = req.ioctlv_vecs;
        const auto& result = vectors.back();
        if (!vectors[0].addr || vectors[0].len != 64 || !result.addr || result.len != 4)
            return IPC_EINVAL;
        vnand_init();
        const auto path = read_path(ctx, vectors[0].addr);
        if (!g_vnand_dirs.count(path)) {
            if (find_file(path) >= 0) return FS_INVALID_TYPE;
            std::cout << "[FS] " << (usage ? "GetUsage" : "ReadDir")
                      << ": no such directory '" << path << "'\n";
            return IPC_ENOENT;
        }

        if (usage) {
            if (!vectors[1].addr || vectors[1].len != 4) return IPC_EINVAL;
            const auto prefix = path == "/" ? path : path + "/";
            constexpr uint32_t cluster_size = 0x4000;
            uint32_t clusters = 0;
            uint32_t nodes = 0;
            for (const auto& dir : g_vnand_dirs)
                nodes += dir == path || dir.compare(0, prefix.size(), prefix) == 0;
            for (const auto& file : g_vnand_files) {
                if (file.path.compare(0, prefix.size(), prefix) != 0) continue;
                ++nodes;
                clusters += (file.data.size() + cluster_size - 1) / cluster_size;
            }
            ctx.mmu.write32(vectors[1].addr, clusters);
            ctx.mmu.write32(result.addr, nodes);
            return IPC_OK;
        }

        std::set<std::string> children;
        for (const auto& dir : g_vnand_dirs) {
            if (dir != path && parent_path(dir) == path)
                children.insert(dir.substr(dir.rfind('/') + 1));
        }
        for (const auto& file : g_vnand_files) {
            if (parent_path(file.path) == path)
                children.insert(file.path.substr(file.path.rfind('/') + 1));
        }
        uint32_t count = children.size();
        if (list) {
            if (!vectors[1].addr || vectors[1].len != 4 || !vectors[2].addr)
                return IPC_EINVAL;
            const uint32_t max_count = ctx.mmu.read32(vectors[1].addr);
            if (uint64_t{max_count} * 13 != vectors[2].len) return IPC_EINVAL;
            uint32_t cursor = vectors[2].addr;
            count = std::min(count, max_count);
            auto child = children.begin();
            for (uint32_t i = 0; i < count; ++i, ++child) {
                const auto length = std::min<size_t>(child->size(), 12);
                for (size_t j = 0; j < length; ++j)
                    ctx.mmu.write8(cursor++, (*child)[j]);
                ctx.mmu.write8(cursor++, 0);
            }
        }
        ctx.mmu.write32(result.addr, count);
        return IPC_OK;
    }

    const char* get_name() const override { return "/dev/fs"; }
    bool matches_path(const std::string& path) const override {

        if (path == "/dev/fs") return true;
        if (path.find("/dev/") == 0) return false; 
        return path.find("/") == 0;
    }
    
    int32_t open(CPUContext& ctx, const std::string& path, uint32_t mode) override {
        vnand_init();
        for (int i = 0; i < (int)g_vnand_files.size(); ++i) {
            if (g_vnand_files[i].path == path) {
                for (int s = 0; s < VNAND_FD_MAX; ++s) {
                    if (!g_vnand_handles[s].open) {
                        g_vnand_handles[s] = {i, 0, true};
                        return VNAND_FD_BASE + s;
                    }
                }
                return -106; 
            }
        }
        if (path == "/dev/fs")
            return IPC_OK; 
        std::cout << "[FS] open: no such file " << path << std::endl;
        return IPC_ENOENT; 
    }
    
    int32_t close(CPUContext& ctx, uint32_t fd) override {
        int slot = fd - VNAND_FD_BASE;
        if (slot >= 0 && slot < VNAND_FD_MAX && g_vnand_handles[slot].open) {
            auto& handle = g_vnand_handles[slot];
            handle.open = false;
#ifdef __ANDROID__
            const auto& file = g_vnand_files[handle.file_idx];
            if (handle.dirty && !store_save(file.path, file.data)) return FS_IO_ERROR;
#endif
        }
        return IPC_OK;
    }
    
    int32_t read(CPUContext& ctx, uint32_t fd, uint32_t buf, uint32_t len) override {
        int slot = fd - VNAND_FD_BASE;
        if (slot >= 0 && slot < VNAND_FD_MAX && g_vnand_handles[slot].open) {
            auto& h = g_vnand_handles[slot];
            auto& f = g_vnand_files[h.file_idx];
            uint32_t avail = f.data.size() - h.pos;
            uint32_t to_read = std::min(len, avail);

            uint32_t virt_ptr = buf;
            if (virt_ptr < 0x01800000 || (virt_ptr >= 0x10000000 && virt_ptr < 0x14000000))
                virt_ptr |= 0x80000000;
                
            if (virt_ptr >= 0x80000000 && virt_ptr < 0x94000000 && to_read > 0) {
                for (uint32_t i = 0; i < to_read; ++i) {
                    ctx.mmu.write8(virt_ptr + i, f.data[h.pos + i]);
                }
            }
            h.pos += to_read;
            return to_read;
        }
        return 0; 
    }
    
    int32_t write(CPUContext& ctx, uint32_t fd, uint32_t buf, uint32_t len) override {
        int slot = fd - VNAND_FD_BASE;
        if (slot >= 0 && slot < VNAND_FD_MAX && g_vnand_handles[slot].open) {
            auto& h = g_vnand_handles[slot];
            auto& f = g_vnand_files[h.file_idx];
            if (h.pos + len > f.data.size())
                f.data.resize(h.pos + len, 0);

            uint32_t virt_ptr = buf;
            if (virt_ptr < 0x01800000 || (virt_ptr >= 0x10000000 && virt_ptr < 0x14000000))
                virt_ptr |= 0x80000000;

            if (virt_ptr >= 0x80000000 && virt_ptr < 0x94000000 && len > 0) {
                uint32_t nonzero = 0;
                for (uint32_t i = 0; i < len; ++i) {
                    f.data[h.pos + i] = ctx.mmu.read8(virt_ptr + i);
                    nonzero += f.data[h.pos + i] != 0;
                }
                std::cout << "[FS] write " << f.path << " buf=0x" << std::hex << buf
                          << " pos=0x" << h.pos << " len=0x" << len << std::dec
                          << " nonzero=" << nonzero << std::endl;
            } else {
                std::cout << "[FS] write rejected buf=0x" << std::hex << buf << std::dec << std::endl;
            }
            h.pos += len;
            h.dirty = true;
            return len;
        }
        return 0;
    }

    int32_t seek(CPUContext& ctx, uint32_t fd, int32_t offset, int32_t whence) override {
        int slot = fd - VNAND_FD_BASE;
        if (slot >= 0 && slot < VNAND_FD_MAX && g_vnand_handles[slot].open) {
            auto& h = g_vnand_handles[slot];
            auto& f = g_vnand_files[h.file_idx];
            int64_t position = offset;
            if (whence == 1) position += h.pos;
            else if (whence == 2) position += static_cast<int64_t>(f.data.size());
            else if (whence != 0) return IPC_EINVAL;
            if (position < 0 || position > static_cast<int64_t>(f.data.size()))
                return IPC_EINVAL;
            h.pos = static_cast<uint32_t>(position);
            return h.pos;
        }
        return IPC_OK;
    }
};

std::unique_ptr<IDevice> create_fs_device() {
    return std::make_unique<FSDevice>();
}

} 
