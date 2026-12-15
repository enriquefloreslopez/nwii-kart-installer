"""Stage the installer's own assets (assets/nwii-inst/): the RMCE01 recipe,
the runtime headers the generated code includes, the PGO profile and symbol
order. Nothing here comes from the disc.

usage: stage_assets.py <repo root> <out dir>   (out gets assets/nwii-inst/)
"""
import hashlib, os, shutil, sys

HEADER_EXT = (".h", ".hpp", ".inc", ".inl")


def main(root, out):
    dst = os.path.join(out, "assets", "nwii-inst")
    if os.path.isdir(dst):
        shutil.rmtree(dst)
    rec = os.path.join(dst, "recipe")
    os.makedirs(rec)
    recipes = os.path.join(root, "nWiiRecomp", "recipes")
    for f in ["rmce01.toml", "rmce01-rel-functions.csv", "rmce01-texpack.toml"]:
        shutil.copyfile(os.path.join(recipes, f), os.path.join(rec, f))
    # PGO profile and symbol order keyed by neutral generated names (func_8XXXXXXX);
    # no signature database is shipped.
    pgo = os.environ.get("NWII_PGO_DIR", os.path.join(root, "installer", "pgo"))
    for f in ["mkwii-n29.profdata", "symbol-order.txt"]:
        shutil.copyfile(os.path.join(pgo, f), os.path.join(rec, f))

    # Runtime: every header plus src/game_abi (game_entry.cpp, export maps).
    rt = os.path.join(root, "nWiiRuntime")
    n = 0
    for base, dirs, files in os.walk(rt):
        rel = os.path.relpath(base, rt).replace("\\", "/")
        if rel.split("/")[0] in ("build", "assets", ".git"):
            dirs[:] = []
            continue
        for f in files:
            keep = f.endswith(HEADER_EXT) or rel == "src/game_abi"
            if not keep:
                continue
            d = os.path.join(dst, "runtime", rel)
            os.makedirs(d, exist_ok=True)
            shutil.copyfile(os.path.join(base, f), os.path.join(d, f))
            n += 1

    licenses = os.path.join(dst, "LICENSES.txt")
    with open(licenses, "w", newline="\n") as f:
        f.write("nWiiRecomp / nWiiRuntime: see the project LICENSE (non-commercial).\n"
                "recipe/mkwii-n29.profdata: PGO counters keyed by generated function names\n"
                "  (neutral generated names); no game code or data.\n")
    shutil.copyfile(os.path.join(root, "LICENSE"), os.path.join(dst, "LICENSE"))

    # VERSION: hash of everything staged (the app re-extracts when it changes).
    h = hashlib.sha256()
    for base, _, files in sorted(os.walk(dst)):
        for f in sorted(files):
            p = os.path.join(base, f)
            h.update(os.path.relpath(p, dst).replace("\\", "/").encode())
            with open(p, "rb") as fh:
                h.update(fh.read())
    with open(os.path.join(dst, "VERSION"), "w", newline="\n") as f:
        f.write(h.hexdigest()[:16] + "\n")
    print(f"nwii-inst: {n} runtime files, version {h.hexdigest()[:16]}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
