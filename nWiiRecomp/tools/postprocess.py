#!/usr/bin/env python3
"""Run the post-export passes in order on an export directory:
gpr_locals.py, indirect_calls.py, abi_reload.py, lazy_flush.py, entry_fast.py,
frame_pacing.py, native_math.py, tail_calls.py, indirect_ic.py.

Usage: postprocess.py <export dir> [--recipe recipe.toml]
(after nwiirecomp.exe <toml>). With --recipe, its [postprocess] table sets
gpr_locals_files / gpr_locals_all (instead of the GPR_LOCALS_FILES and
GPR_LOCALS_ALL environment variables); the other recipe settings are the
values built into the passes. This is the reference of the C++ port
(nwiipostprocess, nWiiRecomp/src/postprocess/), which gives the same bytes.
"""
import os
import subprocess
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
args = sys.argv[1:]
env = dict(os.environ)
if "--recipe" in args:
    i = args.index("--recipe")
    import tomllib
    with open(args[i + 1], "rb") as f:
        pp = tomllib.load(f).get("postprocess", {})
    del args[i:i + 2]
    if "gpr_locals_files" in pp:
        env["GPR_LOCALS_FILES"] = ",".join(pp["gpr_locals_files"])
    env.pop("GPR_LOCALS_ALL", None)
    if pp.get("gpr_locals_all"):
        env["GPR_LOCALS_ALL"] = "1"
for tool in ("gpr_locals.py", "indirect_calls.py", "abi_reload.py", "lazy_flush.py", "entry_fast.py",
             "frame_pacing.py", "native_math.py", "tail_calls.py", "indirect_ic.py"):
    subprocess.run([sys.executable, "-I", str(here / tool), args[0]], check=True, env=env)
