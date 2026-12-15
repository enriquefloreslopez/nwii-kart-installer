#!/usr/bin/env python3
"""Regenerate nWiiRecomp/src/postprocess/pp_strings.inc: the text the passes insert
verbatim (MARK, PRELUDE, DECL, HELPER... and the paired-single table), taken from
these Python passes so the C++ port inserts exactly the same bytes.

usage: python -I gen_pp_strings.py nWiiRecomp/tools > nWiiRecomp/src/postprocess/pp_strings.inc
"""
import sys, importlib
sys.path.insert(0, sys.argv[1])
out = []
def lit(name, s):
    out.append(f"static const char* const {name} =")
    parts = s.split("\n")
    for i, p in enumerate(parts):
        last = i == len(parts) - 1
        if last and p == "":
            break
        esc = p.replace("\\", "\\\\").replace('"', '\\"')
        out.append(f'    "{esc}' + ("" if last else "\\n") + '"')
    if s == "":
        out.append('    ""')
    out[-1] += ";"
mods = {m: importlib.import_module(m) for m in
        ["gpr_locals", "indirect_calls", "abi_reload", "lazy_flush", "entry_fast", "frame_pacing",
         "native_math", "tail_calls", "indirect_ic"]}
for m, mod in mods.items():
    for attr in ["MARK", "PRELUDE", "DECL", "HELPER", "RAM_ANCHOR", "RAM_HELPERS"]:
        if hasattr(mod, attr) and isinstance(getattr(mod, attr), str):
            lit(f"k_{m}_{attr}", getattr(mod, attr))
g = mods["gpr_locals"]
out.append("struct PsOp { const char* name; int nops; const char* code; };")
out.append("static const PsOp k_ps_ops[] = {")
for k, (n, code) in g.PS_OPS.items():
    out.append(f'    {{"{k}", {n}, "{code}"}},')
out.append("};")
print("// Generated from nWiiRecomp/tools/*.py by tools/gen_pp_strings.py: text the passes insert verbatim.")
print("// Do not edit by hand; keep in sync with the Python reference.")
print("#pragma once")
print("\n".join(out))
