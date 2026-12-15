#!/usr/bin/env python3
"""Reload only volatile registers after a call that returned normally.

gpr_locals.py reloads every register local after each call, because the
callee may change any register. A guest function that returns to its caller
(ctx.pc == the return address) follows the PowerPC EABI, though: r1, r2,
r13, r14-r31, f14-f31 and CR2-CR4 come back as they were (the callee saves
and restores them), so their locals are still right and only the volatile
ones (r0, r3-r12, f0-f13, CR0/1/5/6/7) need reloading.

When the call does not return normally (thread switch, longjmp, exception),
ctx holds another context; the caller then returns without storing its
locals (it stored them before the call), so stale values never reach ctx.

Not applied to the compiler's register save/restore helpers (_restgpr_N and
friends at 0x80020990-0x80020AA4), whose whole point is to change
non-volatile registers, nor to runtime calls (micro_interpret, syscalls),
nor to functions that set r1/r2/r13 themselves (__init_registers, context
loads): found by scanning every function body first.

Run after gpr_locals.py and indirect_calls.py: abi_reload.py <export dir>.
"""
import re
import sys
from pathlib import Path

MARK = "// abi_reload: processed\n"
NO_ABI = (0x80020990, 0x80020AA4)

NWR_RE = re.compile(r"^#define NW_R \((.*)\)$", re.M)
DIRECT_RE = re.compile(
    r"ctx\.pc = (0x[0-9A-Fa-f]+); \(NW_F, (\w+)\(ctx\), NW_R\);(\n\s*)"
    r"if \(ctx\.pc != (0x[0-9A-Fa-f]+)\) \{ \(void\)NW_F; return; \}")
INDIRECT_RE = re.compile(
    r"if \(!\(NW_F, nw_pp = nw_call_indirect\(ctx\), NW_R, nw_pp\) \|\| ctx\.pc != (0x[0-9A-Fa-f]+)\) "
    r"\{ \(void\)NW_F; return; \}")


def volatile(name):
    m = re.fullmatch(r"g(\d+)", name)
    if m:
        n = int(m.group(1))
        return n == 0 or 3 <= n <= 12
    m = re.fullmatch(r"[fq](\d+)", name)
    if m:
        return int(m.group(1)) <= 13
    m = re.fullmatch(r"c(\d+)_\w+", name)
    if m:
        return int(m.group(1)) in (0, 1, 5, 6, 7)
    return True


FUNC_RE = re.compile(r"^(?:static )?void (\w+)\(CPUContext& ctx\) \{$", re.M)
# r1 changes that are not a stack frame being built or torn down, and any
# write of r2/r13 (constant in EABI code).
BAD_WRITE_RE = re.compile(
    r"^\s*(?:g(?:2|13) = |ctx\.gpr\[(?:2|13)\] = (?!g)|"
    r"g1 = (?!ea;|g1 \+ |g\d+;|nw_rd32\(ctx, nwb, g1 \+ 0\))|"
    r"ctx\.gpr\[1\] = (?!g1\b))", re.M)

RESTORE_RE = re.compile(r"^\s*(?:g(?:1[4-9]|2\d|3[01])|ctx\.gpr\[(?:1[4-9]|2\d|3[01])\]) = "
                        r"(?:nw_rd32|ctx\.mmu\.read32)\(", re.M)


def unsafe_functions(files):
    bad = set()
    for f in files:
        src = f.read_text(encoding="utf-8")
        starts = [(m.start(), m.group(1)) for m in FUNC_RE.finditer(src)]
        for i, (pos, name) in enumerate(starts):
            end = starts[i + 1][0] if i + 1 < len(starts) else len(src)
            body = src[pos:end]
            body = "\n".join(l for l in body.split("\n") if not l.startswith("#define"))
            if BAD_WRITE_RE.search(body):
                bad.add(name)
            # No stack frame but loads into r14-r31: a register restore
            # helper (_restgpr_N, also in RELs) or a context load.
            elif "g1 = ea;" not in body and RESTORE_RE.search(body):
                bad.add(name)
    return bad


UNSAFE = set()


def process(path):
    src = path.read_text(encoding="utf-8")
    if MARK in src:
        return 0
    n = 0

    def add_rv(m):
        parts = [p.strip() for p in m.group(1).split(",")]
        keep = [p for p in parts if p != "0" and volatile(p.split("=")[0].strip())]
        return m.group(0) + "\n#define NW_RV (" + ", ".join(keep + ["0"]) + ")"

    src = NWR_RE.sub(add_rv, src)
    src = src.replace("#undef NW_R\n", "#undef NW_R\n#undef NW_RV\n")

    def direct(m):
        nonlocal n
        target = int(m.group(1), 16)
        if NO_ABI[0] <= target < NO_ABI[1] or m.group(2) in UNSAFE:
            return m.group(0)
        n += 1
        return (f"ctx.pc = {m.group(1)}; (NW_F, {m.group(2)}(ctx), NW_RV);{m.group(3)}"
                f"if (ctx.pc != {m.group(4)}) return;")

    def indirect(m):
        nonlocal n
        n += 1
        return (f"if (!(NW_F, nw_pp = nw_call_indirect(ctx), NW_RV, nw_pp) || "
                f"ctx.pc != {m.group(1)}) return;")

    src = DIRECT_RE.sub(direct, src)
    src = INDIRECT_RE.sub(indirect, src)
    path.write_text(MARK + src, encoding="utf-8")
    return n


def main():
    root = Path(sys.argv[1])
    files = sorted(root.glob("output_*.cpp"))
    UNSAFE.update(unsafe_functions(files))
    print("abi_reload: full reload kept for", len(UNSAFE), "functions:",
          " ".join(sorted(UNSAFE)[:40]))
    total = sum(process(f) for f in files)
    print(f"abi_reload: {total} call sites reload only volatile registers")


if __name__ == "__main__":
    main()
