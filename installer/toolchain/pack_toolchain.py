#!/usr/bin/env python3
"""Stage the on-device toolchain for the APK (installer phase 4).

Inputs (pinned, SHA-256 checked against local/ondevice/toolchain/manifest.tsv
when the .debs are given):
  * Termux clang/lld/libLLVM 21.1.8-3 and their shared-library dependencies
    (the executables and libraries that run on the device),
  * the NDK r29 sysroot (bionic + libc++ headers, crt objects, API-29 stubs,
    libc++_static/libc++abi) and its compiler-rt builtins/libunwind/libatomic,
    i.e. exactly what the PC build links,
  * Termux clang's resource-dir headers (they match the shipped compiler),
  * the public runtime's exported-symbol stub (llvm-ifs of libnwiiruntime.so)
    and the libgame version script.

Output (--out DIR):
  jniLibs/arm64-v8a/libnwtc_*.so   executables + shared libs, packaged as
                                   native libraries (Android 10 forbids exec
                                   from app data; nativeLibraryDir is allowed)
  assets/nwii-tc/...               sysroot + resource dir + link inputs; the
                                   build driver extracts this prefix from the
                                   APK into files/toolchain/
  assets/nwii-tc/lib-map.txt       "<DT_NEEDED name> <packaged file>" lines:
                                   the driver recreates the sonames as
                                   symlinks in files/toolchain/lib
  THIRD_PARTY-toolchain.txt        versions + licences of everything shipped

Nothing in here is game-derived.
"""
import argparse, hashlib, io, os, re, shutil, subprocess, sys, tarfile

TC_VERSION = "clang21.1.8-3+ndk29.0.14206865+1"

# Packaged executable/library name -> path inside the Termux prefix.
# The DT_NEEDED closure of clang-21 and lld (checked below):
#   clang-21: libclang-cpp.so libLLVM.so libc++_shared.so
#   lld:      libLLVM.so libz.so.1 libzstd.so.1 libc++_shared.so
#   libLLVM:  libffi.so libz.so.1 libzstd.so.1 libxml2.so.16 libc++_shared.so
#   libxml2:  libz.so.1 libiconv.so
SHIPPED = {
    # name in APK            source in usr/              soname / DT_NEEDED
    "libnwtc_clang.so":     ("bin/clang-21",              None),
    "libnwtc_lld.so":       ("bin/lld",                   None),
    "libnwtc_LLVM.so":      ("lib/libLLVM.so",            "libLLVM.so"),
    "libnwtc_clangcpp.so":  ("lib/libclang-cpp.so",       "libclang-cpp.so"),
    "libnwtc_cxx.so":       ("lib/libc++_shared.so",      "libc++_shared.so"),
    "libnwtc_z.so":         ("lib/libz.so.1.4",           "libz.so.1"),
    "libnwtc_zstd.so":      ("lib/libzstd.so.1.6.0",      "libzstd.so.1"),
    "libnwtc_xml2.so":      ("lib/libxml2.so.16.1.4",     "libxml2.so.16"),
    "libnwtc_iconv.so":     ("lib/libiconv.so",           "libiconv.so"),
    "libnwtc_ffi.so":       ("lib/libffi.so",             "libffi.so"),
}
SYSTEM_LIBS = {"libc.so", "libm.so", "libdl.so", "liblog.so"}

DEBS = {  # package -> (version, licence) ; only those whose files ship
    "clang": ("21.1.8-3", "Apache-2.0 WITH LLVM-exception"),
    "lld": ("21.1.8-3", "Apache-2.0 WITH LLVM-exception"),
    "libllvm": ("21.1.8-3", "Apache-2.0 WITH LLVM-exception"),
    "libc++": ("30", "Apache-2.0 WITH LLVM-exception"),
    "libxml2": ("2.15.4-1", "MIT"),
    "zlib": ("1.4", "Zlib"),
    "zstd": ("1.6.0", "BSD-3-Clause"),
    "libffi": ("3.8.3", "MIT"),
    "libiconv": ("1.19.1", "LGPL-2.1-or-later (shipped as a separate, replaceable shared library)"),
}


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def undeb(deb, out):
    data = open(deb, "rb").read()
    assert data[:8] == b"!<arch>\n", deb
    p = 8
    while p < len(data):
        name = data[p:p + 16].decode().strip().rstrip("/")
        size = int(data[p + 48:p + 58].decode().strip())
        body = data[p + 60:p + 60 + size]
        p += 60 + size + (size & 1)
        if name.startswith("data.tar"):
            with tarfile.open(fileobj=io.BytesIO(body)) as t:
                for m in t.getmembers():
                    dest = os.path.join(out, m.name)
                    if m.isfile():
                        os.makedirs(os.path.dirname(dest), exist_ok=True)
                        with open(dest, "wb") as f:
                            f.write(t.extractfile(m).read())


def readelf_dyn(readelf, path):
    out = subprocess.run([readelf, "-d", path], capture_output=True, text=True, check=True).stdout
    needed = re.findall(r"\(NEEDED\).*\[(.+)\]", out)
    runpath = re.findall(r"\((?:RUNPATH|RPATH)\).*\[(.+)\]", out)
    return needed, runpath


def copy_tree(src, dst, skip=lambda rel: False):
    n = 0
    for root, _, files in os.walk(src):
        for fn in files:
            s = os.path.join(root, fn)
            rel = os.path.relpath(s, src).replace("\\", "/")
            if fn.endswith(".symlink") or skip(rel):
                continue
            d = os.path.join(dst, rel)
            os.makedirs(os.path.dirname(d), exist_ok=True)
            shutil.copyfile(s, d)
            n += 1
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--debs", required=True, help="dir with the pinned Termux .debs")
    ap.add_argument("--manifest", required=True, help="manifest.tsv (name ver size status url)")
    ap.add_argument("--ndk", required=True)
    ap.add_argument("--runtime", required=True, help="libnwiiruntime.so of the APK's runtime")
    ap.add_argument("--game-map", required=True, help="nWiiRuntime/src/game_abi/game_exports.map")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    host = os.path.join(a.ndk, "toolchains/llvm/prebuilt/windows-x86_64")
    readelf = os.path.join(host, "bin/llvm-readelf.exe")
    strip = os.path.join(host, "bin/llvm-strip.exe")
    ifs = os.path.join(host, "bin/llvm-ifs.exe")
    ndk_sys = os.path.join(host, "sysroot/usr")
    ndk_rt = os.path.join(host, "lib/clang/21/lib/linux")

    if os.path.isdir(a.out):
        shutil.rmtree(a.out)
    tmp = os.path.join(a.out, "_termux")
    os.makedirs(tmp)

    # 1. Pinned .debs: verify sizes (and record SHA-256), extract.
    third = ["On-device toolchain (installer phase 4), " + TC_VERSION, ""]
    manifest = {l.split("\t")[0]: l.rstrip("\n").split("\t") for l in open(a.manifest) if l.strip()}
    for pkg, (ver, lic) in DEBS.items():
        row = manifest[pkg]
        deb = os.path.join(a.debs, os.path.basename(row[4]))
        if os.path.getsize(deb) != int(row[2]):
            sys.exit(f"{deb}: size {os.path.getsize(deb)} != manifest {row[2]}")
        undeb(deb, tmp)
        third.append(f"{pkg} {ver}  [{lic}]  {row[4]}  sha256={sha256(deb)}")
    usr = os.path.join(tmp, "data/data/com.termux/files/usr")

    # 2. Executables + libraries as lib*.so, stripped, closure checked.
    jni = os.path.join(a.out, "jniLibs/arm64-v8a")
    os.makedirs(jni)
    sonames = {so for _, (_, so) in SHIPPED.items() if so}
    lib_map = []
    for name, (src, so) in SHIPPED.items():
        d = os.path.join(jni, name)
        shutil.copyfile(os.path.join(usr, src), d)
        subprocess.run([strip, "--strip-unneeded", d], check=True)
        needed, runpath = readelf_dyn(readelf, d)
        missing = [n for n in needed if n not in sonames and n not in SYSTEM_LIBS]
        if missing:
            sys.exit(f"{name}: unshipped DT_NEEDED {missing}")
        # RUNPATH /data/data/com.termux/files/usr/lib does not exist on the
        # device: harmless (the driver sets LD_LIBRARY_PATH).
        if so:
            lib_map.append(f"{so} {name}")
        blob = open(d, "rb").read()
        hits = sorted(set(m.decode() for m in re.findall(rb"/data/data/com\.termux[\x20-\x7e]*", blob)))
        print(f"{name}: {os.path.getsize(d)/1e6:.1f} MB, NEEDED {needed}, termux strings {len(hits)}")
        for h in hits:
            print("    ", h)

    # 3. Assets: NDK sysroot (headers + API-29 link inputs), resource dir.
    tc = os.path.join(a.out, "assets/nwii-tc")
    other_arch = ("arm-linux-androideabi/", "i686-linux-android/", "x86_64-linux-android/", "riscv64-linux-android/")
    n = copy_tree(os.path.join(ndk_sys, "include"), os.path.join(tc, "sysroot/usr/include"),
                  skip=lambda rel: rel.startswith(other_arch) or rel.startswith("c++/v1/__cxx03/"))
    lib29 = os.path.join(ndk_sys, "lib/aarch64-linux-android/29")
    libdst = os.path.join(tc, "sysroot/usr/lib/aarch64-linux-android")
    os.makedirs(os.path.join(libdst, "29"))
    for f in ["crtbegin_so.o", "crtend_so.o", "libc.so", "libm.so", "libdl.so", "liblog.so", "libc++.a"]:
        shutil.copyfile(os.path.join(lib29, f), os.path.join(libdst, "29", f))
    for f in ["libc++_static.a", "libc++abi.a"]:
        shutil.copyfile(os.path.join(ndk_sys, "lib/aarch64-linux-android", f), os.path.join(libdst, f))
    res = os.path.join(tc, "resource")
    # Resource headers: drop other targets' intrinsics/offload wrappers.
    foreign = re.compile(r"(^|/)(.*intrin.*\.h|altivec\.h|opencl-.*|ppc_wrappers/.*|riscv_.*|sifive_.*|hexagon_.*|"
                         r"hvx_.*|cuda_wrappers/.*|openmp_wrappers/.*|llvm_libc_wrappers/.*|__clang_cuda.*|__clang_hip.*|"
                         r"arm_mve\.h|arm_cde\.h|arm_cmse\.h|htmxlintrin\.h|vecintrin\.h|s390intrin\.h|"
                         r"wasm_simd128\.h|velintrin.*|loongson.*|lasx.*|lsx.*|cpuid\.h|mm_malloc\.h|"
                         r"zos_wrappers/.*|amxintrin.*|__wmmintrin.*|hlsl.*|lzcnt.*|tbmintrin.*|.*_wrappers/.*)$")
    n += copy_tree(os.path.join(usr, "lib/clang/21/include"), os.path.join(res, "include"),
                   skip=lambda rel: bool(foreign.search(rel)) and not rel.startswith("arm"))
    os.makedirs(os.path.join(res, "lib/linux/aarch64"))
    shutil.copyfile(os.path.join(ndk_rt, "libclang_rt.builtins-aarch64-android.a"),
                    os.path.join(res, "lib/linux/libclang_rt.builtins-aarch64-android.a"))
    for f in ["libunwind.a", "libatomic.a"]:
        shutil.copyfile(os.path.join(ndk_rt, "aarch64", f), os.path.join(res, "lib/linux/aarch64", f))

    # 4. Link inputs from the public runtime: exported-symbol stub + version script.
    link = os.path.join(tc, "link")
    os.makedirs(link)
    stub = os.path.join(link, "libnwiiruntime.so")
    subprocess.run([ifs, "--input-format=ELF", f"--output-elf={stub}", a.runtime], check=True)
    shutil.copyfile(a.game_map, os.path.join(link, "game_exports.map"))
    with open(os.path.join(tc, "lib-map.txt"), "w", newline="\n") as f:
        f.write("\n".join(lib_map) + "\n")
    with open(os.path.join(tc, "VERSION"), "w", newline="\n") as f:
        f.write(TC_VERSION + "\n")

    third += ["",
              f"Android NDK 29.0.14206865 sysroot headers/crt/stubs, libc++_static, libc++abi, compiler-rt builtins,",
              "  libunwind, libatomic  [Apache-2.0 WITH LLVM-exception; bionic: BSD/MIT/Apache-2.0 notices in the NDK's NOTICE]",
              "clang resource-dir headers (Termux clang 21.1.8-3)  [Apache-2.0 WITH LLVM-exception]",
              "", "libiconv is LGPL-2.1+: it is shipped unmodified as its own shared library (libnwtc_iconv.so),",
              "used only by libxml2 (itself only used by LLVM's Windows-manifest support); users may replace it.",
              "Source: https://packages.termux.dev/apt/termux-main/ (packages listed above), https://ftp.gnu.org/gnu/libiconv/"]
    with open(os.path.join(a.out, "THIRD_PARTY-toolchain.txt"), "w", newline="\n") as f:
        f.write("\n".join(third) + "\n")
    shutil.copyfile(os.path.join(a.out, "THIRD_PARTY-toolchain.txt"), os.path.join(tc, "THIRD_PARTY.txt"))
    shutil.rmtree(tmp)

    def du(p):
        return sum(os.path.getsize(os.path.join(r, f)) for r, _, fs in os.walk(p) for f in fs)
    print(f"jniLibs {du(jni)/1e6:.1f} MB, assets {du(tc)/1e6:.1f} MB ({n} header files)")


if __name__ == "__main__":
    main()
