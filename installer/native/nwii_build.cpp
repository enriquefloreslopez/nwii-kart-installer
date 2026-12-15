// On-device build driver: see nwii_build.h.
#include "nwii_build.h"

#include "runtime/game_abi.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

extern char **environ;

namespace {

using Clock = std::chrono::steady_clock;

void set_error(char *error, size_t size, const char *fmt, ...) {
  if (!error || !size) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(error, size, fmt, ap);
  va_end(ap);
}

bool read_file(const std::string &path, std::string &out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

bool exists(const std::string &p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}

bool mkdirs(const std::string &path) {
  std::string cur;
  for (size_t i = 0; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') {
      if (!cur.empty() && mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) return false;
    }
    if (i < path.size()) cur += path[i];
  }
  return true;
}

uint64_t fnv(uint64_t h, const void *data, size_t n) {
  const auto *p = static_cast<const unsigned char *>(data);
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
  return h;
}
uint64_t fnv(uint64_t h, const std::string &s) { return fnv(fnv(h, s.data(), s.size()), "\0", 1); }

// ---------------------------------------------------------------- system ---
struct Sample {
  uint32_t mem_avail_kb = 0, swap_free_kb = 0;
  int temp_c = -1;
};

Sample sample_system(const NwiiBuildConfig *c = nullptr) {
  Sample s;
  if (c && c->read_temp_c) {
    s.temp_c = c->read_temp_c(c->user);
  } else if (c && c->temp_file) {
    if (FILE *f = fopen(c->temp_file, "r")) {
      double v;
      if (fscanf(f, "%lf", &v) == 1 && v > 0 && v < 150) s.temp_c = (int)v;
      fclose(f);
    }
  }
  if (FILE *f = fopen("/proc/meminfo", "r")) {
    char line[256];
    while (fgets(line, sizeof line, f)) {
      unsigned long v;
      if (sscanf(line, "MemAvailable: %lu", &v) == 1) s.mem_avail_kb = (uint32_t)v;
      else if (sscanf(line, "SwapFree: %lu", &v) == 1) s.swap_free_kb = (uint32_t)v;
    }
    fclose(f);
  }
  // Hottest plausible thermal zone (m°C or °C depending on the driver).
  if (DIR *d = opendir("/sys/class/thermal")) {
    while (dirent *e = readdir(d)) {
      if (strncmp(e->d_name, "thermal_zone", 12) != 0) continue;
      std::string p = std::string("/sys/class/thermal/") + e->d_name + "/temp";
      if (FILE *f = fopen(p.c_str(), "r")) {
        long v;
        if (fscanf(f, "%ld", &v) == 1) {
          if (v > 1000) v /= 1000;
          if (v > 0 && v < 150 && v > s.temp_c) s.temp_c = (int)v;
        }
        fclose(f);
      }
    }
    closedir(d);
  }
  if (s.temp_c < 0) {  // fallback: battery (deci-°C)
    if (FILE *f = fopen("/sys/class/power_supply/battery/temp", "r")) {
      long v;
      if (fscanf(f, "%ld", &v) == 1) s.temp_c = (int)(v / 10);
      fclose(f);
    }
  }
  return s;
}

// RSS + swap of a process (kB): /proc/<pid>/status VmRSS + VmSwap.
uint32_t proc_footprint_kb(pid_t pid) {
  char path[64];
  snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
  FILE *f = fopen(path, "r");
  if (!f) return 0;
  char line[256];
  unsigned long rss = 0, swap = 0, v;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "VmRSS: %lu", &v) == 1) rss = v;
    else if (sscanf(line, "VmSwap: %lu", &v) == 1) swap = v;
  }
  fclose(f);
  return (uint32_t)(rss + swap);
}

// ------------------------------------------------------------------- zip ---
struct ZipEntry {
  std::string name;
  uint16_t method;
  uint32_t csize, usize, local_off;
};

uint16_t rd16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t rd32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

bool zip_list(FILE *f, std::vector<ZipEntry> &out, std::string &err) {
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  long tail = std::min<long>(size, 65536 + 22);
  std::vector<unsigned char> buf(tail);
  fseek(f, size - tail, SEEK_SET);
  if (fread(buf.data(), 1, tail, f) != (size_t)tail) return err = "short read", false;
  long eocd = -1;
  for (long i = tail - 22; i >= 0; --i)
    if (rd32(&buf[i]) == 0x06054b50) { eocd = i; break; }
  if (eocd < 0) return err = "no zip end record", false;
  uint16_t count = rd16(&buf[eocd + 10]);
  uint32_t cd_size = rd32(&buf[eocd + 12]), cd_off = rd32(&buf[eocd + 16]);
  std::vector<unsigned char> cd(cd_size);
  fseek(f, cd_off, SEEK_SET);
  if (fread(cd.data(), 1, cd_size, f) != cd_size) return err = "short central dir", false;
  size_t p = 0;
  for (uint16_t i = 0; i < count && p + 46 <= cd.size(); ++i) {
    if (rd32(&cd[p]) != 0x02014b50) return err = "bad central dir", false;
    ZipEntry e;
    e.method = rd16(&cd[p + 10]);
    e.csize = rd32(&cd[p + 20]);
    e.usize = rd32(&cd[p + 24]);
    uint16_t nl = rd16(&cd[p + 28]), xl = rd16(&cd[p + 30]), cl = rd16(&cd[p + 32]);
    e.local_off = rd32(&cd[p + 42]);
    e.name.assign((const char *)&cd[p + 46], nl);
    out.push_back(e);
    p += 46 + nl + xl + cl;
  }
  return true;
}

bool zip_extract(FILE *f, const ZipEntry &e, const std::string &dest, std::string &err) {
  unsigned char lh[30];
  fseek(f, e.local_off, SEEK_SET);
  if (fread(lh, 1, 30, f) != 30 || rd32(lh) != 0x04034b50) return err = "bad local header " + e.name, false;
  fseek(f, e.local_off + 30 + rd16(lh + 26) + rd16(lh + 28), SEEK_SET);
  std::vector<unsigned char> in(e.csize), out(e.usize);
  if (e.csize && fread(in.data(), 1, e.csize, f) != e.csize) return err = "short data " + e.name, false;
  if (e.method == 0) {
    out = in;
  } else if (e.method == 8) {
    z_stream z{};
    if (inflateInit2(&z, -MAX_WBITS) != Z_OK) return err = "inflateInit", false;
    z.next_in = in.data();
    z.avail_in = e.csize;
    z.next_out = out.data();
    z.avail_out = e.usize;
    int r = inflate(&z, Z_FINISH);
    inflateEnd(&z);
    if (r != Z_STREAM_END) return err = "inflate " + e.name, false;
  } else {
    return err = "zip method " + std::to_string(e.method), false;
  }
  size_t slash = dest.rfind('/');
  if (slash != std::string::npos && !mkdirs(dest.substr(0, slash))) return err = "mkdir " + dest, false;
  std::string tmp = dest + ".part";
  FILE *o = fopen(tmp.c_str(), "wb");
  if (!o) return err = "open " + tmp, false;
  bool ok = fwrite(out.data(), 1, out.size(), o) == out.size();
  ok = fclose(o) == 0 && ok;
  if (!ok || rename(tmp.c_str(), dest.c_str()) != 0) return err = "write " + dest, false;
  return true;
}

// ---------------------------------------------------------------- recipe ---
struct Recipe {
  std::string project;
  std::vector<std::string> includes, defines, sources;
  std::string version_script;
};

bool load_recipe(const std::string &dir, Recipe &r, std::string &err) {
  std::ifstream f(dir + "/nwii_build.txt");
  if (f) {
    std::string line;
    while (std::getline(f, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty() || line[0] == '#') continue;
      size_t sp = line.find(' ');
      std::string k = line.substr(0, sp), v = sp == std::string::npos ? "" : line.substr(sp + 1);
      if (k == "project") r.project = v;
      else if (k == "include") r.includes.push_back(v);
      else if (k == "define") r.defines.push_back(v);
      else if (k == "source") r.sources.push_back(v);
      else if (k == "version_script") r.version_script = v;
    }
  } else {
    // Older exports (no recipe): output_N.cpp, main_output.cpp, game_entry.cpp.
    for (int i = 0;; ++i) {
      std::string s = "output_" + std::to_string(i) + ".cpp";
      if (!exists(dir + "/" + s)) break;
      r.sources.push_back(s);
    }
    r.sources.push_back("main_output.cpp");
    r.sources.push_back("nWiiRuntime/src/game_abi/game_entry.cpp");
    r.includes = {"nWiiRuntime/src", "nWiiRuntime/include"};
    r.version_script = "nWiiRuntime/src/game_abi/game_exports.map";
  }
  for (const auto &s : r.sources)
    if (!exists(dir + "/" + s)) return err = "missing source " + s, false;
  if (r.sources.empty()) return err = "recipe lists no sources", false;
  return true;
}

// ---------------------------------------------------------------- spawn ----
pid_t spawn(const std::string &exe, const std::vector<std::string> &args,
            const std::vector<std::string> &env, const std::string &log) {
  std::vector<char *> argv, envp;
  for (auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
  argv.push_back(nullptr);
  for (auto &e : env) envp.push_back(const_cast<char *>(e.c_str()));
  envp.push_back(nullptr);
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
  pid_t pid = -1;
  int r = posix_spawn(&pid, exe.c_str(), &fa, nullptr, argv.data(), envp.data());
  posix_spawn_file_actions_destroy(&fa);
  if (r != 0) return -1;
  setpriority(PRIO_PROCESS, pid, 10);  // keep the UI responsive
  return pid;
}

struct Toolchain {
  std::string dir, libdir, clang, lld, sysroot, resource, version;
  std::vector<std::string> env;
};

bool load_toolchain(const NwiiBuildConfig *c, Toolchain &t, std::string &err) {
  t.dir = c->toolchain_dir;
  t.libdir = c->native_lib_dir;
  t.clang = t.libdir + "/libnwtc_clang.so";
  t.lld = t.libdir + "/libnwtc_lld.so";
  t.sysroot = t.dir + "/sysroot";
  t.resource = t.dir + "/resource";
  if (!read_file(t.dir + "/VERSION", t.version)) return err = "toolchain not installed: " + t.dir, false;
  if (access(t.clang.c_str(), X_OK) != 0) return err = "not executable: " + t.clang, false;
  mkdirs(t.dir + "/tmp");
  // Sonames (lib-map.txt symlinks) first, then the APK's lib dir. TMPDIR:
  // libLLVM's default is Termux's /data/data/com.termux/files/usr/tmp.
  t.env = {"LD_LIBRARY_PATH=" + t.dir + "/lib:" + t.libdir, "TMPDIR=" + t.dir + "/tmp",
           "HOME=" + t.dir, "PATH=/system/bin", "LANG=C"};
  return true;
}

std::string obj_name(const std::string &src) {
  std::string s = src;
  for (auto &ch : s)
    if (ch == '/') ch = '_';
  return s + ".o";
}

struct Job {
  int index;
  pid_t pid;
  Clock::time_point start;
  uint32_t peak_kb = 0;
  bool stopped = false;
};

}  // namespace

// ================================================================= API =====
extern "C" int nwii_tc_install(const char *apk_path, const char *native_lib_dir,
                               const char *toolchain_dir, char *error, size_t error_size) {
  const std::string prefix = "assets/nwii-tc/";
  std::string dest = toolchain_dir, err;
  FILE *f = fopen(apk_path, "rb");
  if (!f) return set_error(error, error_size, "open %s: %s", apk_path, strerror(errno)), -1;
  std::vector<ZipEntry> entries;
  if (!zip_list(f, entries, err)) {
    fclose(f);
    return set_error(error, error_size, "%s: %s", apk_path, err.c_str()), -1;
  }
  const ZipEntry *version = nullptr;
  for (auto &e : entries)
    if (e.name == prefix + "VERSION") version = &e;
  if (!version) {
    fclose(f);
    return set_error(error, error_size, "%s has no %sVERSION", apk_path, prefix.c_str()), -1;
  }
  // Up to date? Compare the APK's VERSION with the installed one.
  std::string have, want;
  read_file(dest + "/VERSION", have);
  std::string vtmp = dest + "/.VERSION.apk";
  mkdirs(dest);
  if (!zip_extract(f, *version, vtmp, err) || !read_file(vtmp, want)) {
    fclose(f);
    return set_error(error, error_size, "%s", err.c_str()), -1;
  }
  unlink(vtmp.c_str());
  if (have != want) {
    unlink((dest + "/VERSION").c_str());
    for (auto &e : entries) {
      if (e.name.compare(0, prefix.size(), prefix) != 0 || e.name.back() == '/' || &e == version)
        continue;
      if (!zip_extract(f, e, dest + "/" + e.name.substr(prefix.size()), err)) {
        fclose(f);
        return set_error(error, error_size, "%s", err.c_str()), -1;
      }
    }
    if (!zip_extract(f, *version, dest + "/VERSION", err)) {
      fclose(f);
      return set_error(error, error_size, "%s", err.c_str()), -1;
    }
  }
  fclose(f);
  // Sonames -> packaged libraries (recreated every time: the APK's lib dir
  // path changes on reinstall).
  std::ifstream map(dest + "/lib-map.txt");
  if (!map) return set_error(error, error_size, "no lib-map.txt"), -1;
  mkdirs(dest + "/lib");
  mkdirs(dest + "/tmp");
  std::string so, file;
  while (map >> so >> file) {
    std::string link = dest + "/lib/" + so, target = std::string(native_lib_dir) + "/" + file;
    if (!exists(target)) return set_error(error, error_size, "missing %s", target.c_str()), -1;
    unlink(link.c_str());
    if (symlink(target.c_str(), link.c_str()) != 0)
      return set_error(error, error_size, "symlink %s: %s", link.c_str(), strerror(errno)), -1;
  }
  return 0;
}

extern "C" int nwii_build_verify(const char *libgame, char *error, size_t error_size) {
  void *h = dlopen(libgame, RTLD_NOW | RTLD_LOCAL);
  if (!h) return set_error(error, error_size, "dlopen: %s", dlerror()), NWII_BUILD_ERR_VERIFY;
  auto entry = reinterpret_cast<NwiiGameEntry>(dlsym(h, NWII_GAME_ENTRY));
  if (!entry) {
    dlclose(h);
    return set_error(error, error_size, "no %s", NWII_GAME_ENTRY), NWII_BUILD_ERR_VERIFY;
  }
  const NwiiGameApi *api = entry();
  int rc = 0;
  if (!api || api->abi_version != NWII_GAME_ABI_VERSION || api->size < sizeof(NwiiGameApi) ||
      !api->run_game) {
    set_error(error, error_size, "bad game ABI (version %u size %u, runtime wants %u)",
              api ? api->abi_version : 0, api ? api->size : 0, NWII_GAME_ABI_VERSION);
    rc = NWII_BUILD_ERR_VERIFY;
  } else {
    set_error(error, error_size, "ok: ABI %u, size %u, game %s", api->abi_version, api->size,
              api->game_id ? api->game_id : "?");
  }
  dlclose(h);
  return rc;
}

extern "C" int nwii_build_game(const NwiiBuildConfig *c, char *error, size_t error_size) {
  std::string err;
  Toolchain tc;
  if (!load_toolchain(c, tc, err)) return set_error(error, error_size, "%s", err.c_str()), NWII_BUILD_ERR_TOOLCHAIN;
  Recipe recipe;
  const std::string exp = c->export_dir;
  if (!load_recipe(exp, recipe, err)) return set_error(error, error_size, "%s", err.c_str()), NWII_BUILD_ERR_RECIPE;
  if (c->only) {
    std::vector<std::string> one;
    for (auto &s : recipe.sources)
      if (s == c->only) one.push_back(s);
    if (one.empty()) return set_error(error, error_size, "%s not in recipe", c->only), NWII_BUILD_ERR_RECIPE;
    recipe.sources = one;
  }
  const std::string objdir = c->obj_dir;
  if (!mkdirs(objdir)) return set_error(error, error_size, "mkdir %s", c->obj_dir), NWII_BUILD_ERR_RECIPE;
  const unsigned min_mem_kb = (c->min_mem_mb ? c->min_mem_mb : 400) * 1024u;
  const int max_temp = c->max_temp_c ? c->max_temp_c : 85;
  const std::string opt = c->opt && *c->opt ? c->opt : "-O2";

  // Same flags as the PC split build's generated sources (build-android-split
  // + local/ondevice/gen-flags.cmake), minus -g; PGO optional.
  std::vector<std::string> flags = {
      "--target=aarch64-linux-android29", "--sysroot=" + tc.sysroot, "-resource-dir=" + tc.resource,
      "-DANDROID", "-fdata-sections", "-ffunction-sections", "-funwind-tables",
      "-no-canonical-prefixes", "-D_FORTIFY_SOURCE=2", "-DNDEBUG", "-fPIC",
      "-fno-semantic-interposition", "-fno-stack-protector", "-mcpu=cortex-a73", "-std=gnu++20",
      "-g0", opt, "-w"};
  if (c->profile && *c->profile) {
    flags.push_back(std::string("-fprofile-use=") + c->profile);
    flags.push_back("-fsplit-machine-functions");
  }
  for (auto &d : recipe.defines) flags.push_back("-D" + d);
  for (auto &i : recipe.includes) flags.push_back("-I" + exp + "/" + i);

  // Common part of every object's hash.
  uint64_t base = fnv(1469598103934665603ull, tc.version);
  for (auto &fl : flags)
    if (fl.compare(0, 9, "--sysroot") && fl.compare(0, 13, "-resource-dir") && fl.compare(0, 2, "-I"))
      base = fnv(base, fl);
  if (c->profile && *c->profile) {
    std::string prof;
    read_file(c->profile, prof);
    base = fnv(base, prof);
  }
  {
    std::string fh;
    if (read_file(exp + "/functions.h", fh)) base = fnv(base, fh);
  }

  const int total = (int)recipe.sources.size();
  NwiiBuildProgress pr{};
  pr.total = total;
  auto emit = [&](int ev, int idx, const char *name, const Sample &s, int running) {
    if (!c->callback) return;
    pr.event = ev;
    pr.index = idx;
    pr.name = name;
    pr.mem_avail_kb = s.mem_avail_kb;
    pr.swap_free_kb = s.swap_free_kb;
    pr.temp_c = s.temp_c;
    pr.running = running;
    c->callback(&pr, c->user);
  };

  std::vector<uint64_t> hashes(total);
  std::deque<int> queue;
  int done = 0;
  for (int i = 0; i < total; ++i) {
    std::string src;
    if (!read_file(exp + "/" + recipe.sources[i], src))
      return set_error(error, error_size, "read %s", recipe.sources[i].c_str()), NWII_BUILD_ERR_RECIPE;
    hashes[i] = fnv(base, src);
    std::string o = objdir + "/" + obj_name(recipe.sources[i]), stamp;
    char hex[17];
    snprintf(hex, sizeof hex, "%016llx", (unsigned long long)hashes[i]);
    if (!c->force && exists(o) && read_file(o + ".hash", stamp) && stamp == hex) {
      ++done;
      pr.done = done;
      emit(NWII_BUILD_SKIPPED, i, recipe.sources[i].c_str(), sample_system(c), 0);
    } else {
      queue.push_back(i);
    }
  }

  std::vector<Job> jobs;
  auto kill_all = [&] {
    for (auto &j : jobs) {
      kill(j.pid, SIGKILL);
      waitpid(j.pid, nullptr, 0);
    }
    jobs.clear();
  };
  bool hot = false;
  auto hot_since = Clock::now(), low_since = Clock::now(), last_status = Clock::now();
  bool low = false;
  int failed = -1;

  while (!queue.empty() || !jobs.empty()) {
    if (c->cancel && *c->cancel) {
      kill_all();
      return set_error(error, error_size, "cancelled"), NWII_BUILD_ERR_CANCELLED;
    }
    Sample s = sample_system(c);
    auto now = Clock::now();

    // Thermal: stop everything above the limit, resume 10 C lower.
    if (s.temp_c >= max_temp && !hot) {
      hot = true;
      hot_since = now;
      for (auto &j : jobs) kill(j.pid, SIGSTOP), j.stopped = true;
      emit(NWII_BUILD_PAUSED, -1, "temperature", s, (int)jobs.size());
    } else if (hot && s.temp_c >= 0 && s.temp_c <= max_temp - 10) {
      hot = false;
      for (auto &j : jobs) kill(j.pid, SIGCONT), j.stopped = false;
    }
    if (hot && now - hot_since > std::chrono::minutes(10)) {
      kill_all();
      return set_error(error, error_size, "too hot (%d C) for 10 min", s.temp_c), NWII_BUILD_ERR_THERMAL;
    }

    // Memory.
    bool below = s.mem_avail_kb && s.mem_avail_kb < min_mem_kb;
    if (below && !low) low_since = now;
    low = below;
    if (below && jobs.size() > 1) {
      Job j = jobs.back();
      jobs.pop_back();
      kill(j.pid, SIGKILL);
      waitpid(j.pid, nullptr, 0);
      queue.push_front(j.index);
      emit(NWII_BUILD_REQUEUED, j.index, recipe.sources[j.index].c_str(), s, (int)jobs.size());
    } else if (below && !jobs.empty() &&
               ((s.swap_free_kb < 128 * 1024 && now - low_since > std::chrono::seconds(20)) ||
                (s.mem_avail_kb < min_mem_kb / 2 && now - low_since > std::chrono::seconds(5)))) {
      int idx = jobs.front().index;
      kill_all();
      return set_error(error, error_size, "low memory (%u MB available, %u MB swap free) compiling %s",
                       s.mem_avail_kb / 1024, s.swap_free_kb / 1024, recipe.sources[idx].c_str()),
             NWII_BUILD_ERR_LOW_MEMORY;
    }

    // Start jobs.
    int want = c->jobs > 0 ? std::min(c->jobs, 2) : 1;
    if (c->jobs <= 0 && s.mem_avail_kb > 1536u * 1024u) want = 2;
    if (!jobs.empty() && s.mem_avail_kb < 1536u * 1024u) want = 1;  // 2nd job needs headroom
    if (!queue.empty() && (int)jobs.size() < want && !hot && failed < 0) {
      if (below) {
        if (jobs.empty() && now - low_since > std::chrono::minutes(5)) {
          return set_error(error, error_size, "memory stayed below %u MB for 5 min", min_mem_kb / 1024),
                 NWII_BUILD_ERR_LOW_MEMORY;
        }
        if (jobs.empty() && now - last_status > std::chrono::seconds(10)) {
          emit(NWII_BUILD_PAUSED, -1, "memory", s, 0);
          last_status = now;
        }
      } else {
        int i = queue.front();
        queue.pop_front();
        const std::string &src = recipe.sources[i];
        std::string o = objdir + "/" + obj_name(src);
        std::vector<std::string> args = {"clang++"};
        args.insert(args.end(), flags.begin(), flags.end());
        args.insert(args.end(), {"-c", exp + "/" + src, "-o", o + ".tmp"});
        unlink((o + ".hash").c_str());
        pid_t pid = spawn(tc.clang, args, tc.env, o + ".log");
        if (pid < 0) {
          kill_all();
          return set_error(error, error_size, "spawn %s: %s", tc.clang.c_str(), strerror(errno)),
                 NWII_BUILD_ERR_TOOLCHAIN;
        }
        jobs.push_back({i, pid, Clock::now()});
        emit(NWII_BUILD_START, i, src.c_str(), s, (int)jobs.size());
        continue;  // maybe start a second one right away
      }
    }

    // Reap / sample.
    for (size_t k = 0; k < jobs.size();) {
      Job &j = jobs[k];
      j.peak_kb = std::max(j.peak_kb, proc_footprint_kb(j.pid));
      int st;
      pid_t r = waitpid(j.pid, &st, WNOHANG);
      if (r == 0) {
        ++k;
        continue;
      }
      const std::string &src = recipe.sources[j.index];
      std::string o = objdir + "/" + obj_name(src);
      pr.seconds = std::chrono::duration<double>(Clock::now() - j.start).count();
      pr.peak_kb = j.peak_kb;
      if (r == j.pid && WIFEXITED(st) && WEXITSTATUS(st) == 0 && rename((o + ".tmp").c_str(), o.c_str()) == 0) {
        char hex[17];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)hashes[j.index]);
        std::ofstream(o + ".hash") << hex;
        ++done;
        pr.done = done;
        Job fin = j;
        jobs.erase(jobs.begin() + k);
        emit(NWII_BUILD_DONE, fin.index, src.c_str(), s, (int)jobs.size());
      } else {
        failed = j.index;
        jobs.erase(jobs.begin() + k);
        emit(NWII_BUILD_FAILED, failed, src.c_str(), s, (int)jobs.size());
      }
    }
    if (failed >= 0 && jobs.empty()) {
      return set_error(error, error_size, "compile failed: %s (log %s/%s.log)",
                       recipe.sources[failed].c_str(), c->obj_dir, obj_name(recipe.sources[failed]).c_str()),
             NWII_BUILD_ERR_COMPILE;
    }
    if (now - last_status > std::chrono::seconds(10) && !jobs.empty()) {
      last_status = now;
      pr.peak_kb = jobs.front().peak_kb;
      pr.seconds = std::chrono::duration<double>(now - jobs.front().start).count();
      emit(NWII_BUILD_STATUS, jobs.front().index, recipe.sources[jobs.front().index].c_str(), s,
           (int)jobs.size());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
  if (!c->output) return NWII_BUILD_OK;

  // Link (mirrors the NDK driver's ld.lld line + the split build's options).
  emit(NWII_BUILD_LINK, 0, c->output, sample_system(c), 1);
  const std::string lib29 = tc.sysroot + "/usr/lib/aarch64-linux-android/29";
  const std::string rt = tc.resource + "/lib/linux";
  const std::string builtins = rt + "/libclang_rt.builtins-aarch64-android.a";
  const std::string out = c->output, tmp = out + ".tmp";
  std::vector<std::string> args = {
      "ld.lld", "-EL", "--fix-cortex-a53-843419", "-z", "now", "-z", "relro", "-z",
      "max-page-size=16384", "--use-android-relr-tags", "--pack-dyn-relocs=relr", "--hash-style=gnu",
      "--eh-frame-hdr", "-m", "aarch64linux", "-shared", "-o", tmp, "-soname", NWII_GAME_LIBRARY,
      "--build-id=sha1", "--no-rosegment", "--no-undefined-version", "--fatal-warnings",
      "--no-undefined", "-z", "keep-text-section-prefix", "--gc-sections", "-Bsymbolic",
      "--strip-all",  // like the APK's stripped libgame.so (saves ~10 MB)
      "--version-script=" + exp + "/" + recipe.version_script};
  if (c->symbol_order && *c->symbol_order) {
    args.push_back(std::string("--symbol-ordering-file=") + c->symbol_order);
    args.push_back("--no-warn-symbol-ordering");
  }
  args.insert(args.end(), {lib29 + "/crtbegin_so.o", "-L" + rt + "/aarch64", "-L" + lib29,
                           "-L" + tc.sysroot + "/usr/lib/aarch64-linux-android"});
  for (auto &s : recipe.sources) args.push_back(objdir + "/" + obj_name(s));
  args.insert(args.end(), {tc.dir + "/link/libnwiiruntime.so", "-latomic", "-lm", "-Bstatic", "-lc++",
                           "-Bdynamic", "-lm", builtins, "-l:libunwind.a", "-ldl", "-lc", builtins,
                           "-l:libunwind.a", "-ldl", lib29 + "/crtend_so.o"});
  auto t0 = Clock::now();
  pid_t pid = spawn(tc.lld, args, tc.env, objdir + "/link.log");
  if (pid < 0) return set_error(error, error_size, "spawn lld: %s", strerror(errno)), NWII_BUILD_ERR_TOOLCHAIN;
  uint32_t peak = 0;
  int st = 0;
  for (;;) {
    peak = std::max(peak, proc_footprint_kb(pid));
    pid_t r = waitpid(pid, &st, WNOHANG);
    if (r == pid) break;
    if (c->cancel && *c->cancel) {
      kill(pid, SIGKILL);
      waitpid(pid, nullptr, 0);
      return set_error(error, error_size, "cancelled"), NWII_BUILD_ERR_CANCELLED;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  pr.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
  pr.peak_kb = peak;
  if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
    return set_error(error, error_size, "link failed (log %s/link.log)", c->obj_dir), NWII_BUILD_ERR_LINK;
  if (rename(tmp.c_str(), out.c_str()) != 0)
    return set_error(error, error_size, "rename %s: %s", out.c_str(), strerror(errno)), NWII_BUILD_ERR_LINK;
  emit(NWII_BUILD_LINK, 1, c->output, sample_system(c), 0);
  return NWII_BUILD_OK;
}
