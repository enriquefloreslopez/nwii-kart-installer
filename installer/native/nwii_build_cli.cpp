// Test harness for the on-device build driver, packaged in the debug APK as
// libnwtc_buildcli.so (an executable: Android only allows exec from the
// native library dir). Run it as the app:
//   run-as org.nwiirecomp.mkwii <libdir>/libnwtc_buildcli.so install <apk> <libdir> files/toolchain
//   run-as ... libnwtc_buildcli.so build key=value ...
//   run-as ... libnwtc_buildcli.so verify files/libgame.so   (LD_LIBRARY_PATH=<libdir>)
// build keys: tc= lib= export= obj= out= opt= profile= order= only= jobs= minmem= maxtemp= force=1 tempfile=
#include "nwii_build.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#include <sys/stat.h>

static void progress(const NwiiBuildProgress *p, void *) {
  static const char *names[] = {"start", "done", "skip", "requeue", "pause", "FAIL", "link", "status"};
  static auto t0 = std::chrono::steady_clock::now();
  double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  printf("%8.1f %-7s [%d/%d] %-40s %7.1fs peak %5u MB | avail %5u MB swapfree %5u MB %3d C run %d done %d\n", t,
         names[p->event], p->index + 1, p->total, p->name ? p->name : "", p->seconds, p->peak_kb / 1024,
         p->mem_avail_kb / 1024, p->swap_free_kb / 1024, p->temp_c, p->running, p->done);
  fflush(stdout);
}

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  umask(077);
  if (argc < 2) {
    fprintf(stderr, "usage: install <apk> <libdir> <tcdir> | build k=v... | verify <libgame.so>\n");
    return 2;
  }
  char err[1024] = "";
  std::string cmd = argv[1];
  if (cmd == "install" && argc == 5) {
    auto t0 = std::chrono::steady_clock::now();
    int r = nwii_tc_install(argv[2], argv[3], argv[4], err, sizeof err);
    printf("install: %s (%.1f s)\n", r ? err : "ok",
           std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return r ? 1 : 0;
  }
  if (cmd == "verify" && argc == 3) {
    int r = nwii_build_verify(argv[2], err, sizeof err);
    printf("verify: %s\n", err);
    return r;
  }
  if (cmd == "build") {
    std::map<std::string, std::string> kv;
    for (int i = 2; i < argc; ++i) {
      const char *eq = strchr(argv[i], '=');
      if (!eq) return fprintf(stderr, "bad arg %s\n", argv[i]), 2;
      kv[std::string(argv[i], (size_t)(eq - argv[i]))] = eq + 1;
    }
    auto get = [&](const char *k) -> const char * {
      auto it = kv.find(k);
      return it == kv.end() || it->second.empty() ? nullptr : it->second.c_str();
    };
    NwiiBuildConfig c{};
    c.toolchain_dir = get("tc");
    c.native_lib_dir = get("lib");
    c.export_dir = get("export");
    c.obj_dir = get("obj");
    c.output = get("out");
    c.opt = get("opt");
    c.profile = get("profile");
    c.symbol_order = get("order");
    c.only = get("only");
    c.jobs = get("jobs") ? atoi(get("jobs")) : 0;
    c.min_mem_mb = get("minmem") ? atoi(get("minmem")) : 0;
    c.max_temp_c = get("maxtemp") ? atoi(get("maxtemp")) : 0;
    c.force = get("force") ? 1 : 0;
    c.temp_file = get("tempfile");
    c.callback = progress;
    if (!c.toolchain_dir || !c.native_lib_dir || !c.export_dir || !c.obj_dir)
      return fprintf(stderr, "need tc= lib= export= obj=\n"), 2;
    auto t0 = std::chrono::steady_clock::now();
    int r = nwii_build_game(&c, err, sizeof err);
    printf("build: %d %s (%.1f s total)\n", r, r ? err : "ok",
           std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    return r;
  }
  fprintf(stderr, "bad command\n");
  return 2;
}
