#!/usr/bin/env python3
"""Store only the changed registers before a call.

Runs after abi_reload.py. gpr_locals.py keeps the PowerPC registers of a
function in C++ locals and writes all of them back to the CPU context
(NW_F) before every call. A local only needs writing if it was assigned
since the context last held its value:

- at function entry every local was just loaded from the context;
- after a call that returned normally the context matches every local:
  the volatile ones are reloaded from it (NW_RV) and the non-volatile ones
  were either stored before the call or already equal, and the callee
  preserves them (the ABI; functions that do not are reloaded in full by
  abi_reload.py, which also makes them equal);
- a backward-branch poll stores only when it runs, so it does not clear
  anything.

A forward dataflow over the function's instruction labels (fallthrough plus
every goto) gives, at each call, the locals that may differ from the
context; only those are stored, at calls and at every exit of the function
(`(void)NW_F`: blr, tail calls, abnormal paths). The NW_F of the re-entry
switch and of calls the pass does not recognise still store everything,
which is always correct.

The null-target branch of an indirect call now stores everything too, so
both of its paths leave the context matching the locals.

Usage: lazy_flush.py <export dir>
"""
import re
import sys
from pathlib import Path

MARK = "// lazy_flush: processed\n"

FUNC_RE = re.compile(r"^void (\w+)\(CPUContext& ctx\) \{\n(.*?)^#undef NW_F\n", re.M | re.S)
DEF_F_RE = re.compile(r"^#define NW_F \((.*)\)$", re.M)
PAIR_RE = re.compile(r"(ctx\.[\w\[\]\.]+) = (\w+)")
LABEL_RE = re.compile(r"^(loc_[0-9A-F]+): ;$", re.M)
NULL_RE = re.compile(r"\} else nwii::runtime::note_null_call\((0x[0-9A-F]+), ctx\.lr\);")

LOCAL = r"(?:g\d+|f\d+|q\d+|c\d_(?:lt|gt|eq|so)|cctr)"
EVENT_RE = re.compile(
    r"(?P<call>\(NW_F, [\w:]+\(ctx\), NW_RV?\))"
    r"|(?P<ind>\(NW_F, nw_pp = nw_call_indirect\(ctx\), NW_RV, nw_pp\))"
    r"|(?P<poll>\(NW_F, process_pending_callbacks\(ctx\)\))"
    r"|(?P<bare>\(void\)NW_F\b)"
    r"|goto (?P<goto>loc_[0-9A-F]+);"
    r"|(?P<psq>\w+\(ctx, " + LOCAL + r", " + LOCAL + r",)"
    r"|(?<![\w.\[])(?P<w1>" + LOCAL + r")\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)"
    r"|(?:\+\+|--)(?P<w2>" + LOCAL + r")\b"
    r"|(?<![\w.\[])(?P<w3>" + LOCAL + r")(?:\+\+|--)"
)
PSQ_ARGS_RE = re.compile(r"\(ctx, (" + LOCAL + r"), (" + LOCAL + r"),")


def process_function(body):
    m = DEF_F_RE.search(body)
    if not m:
        return body, 0, 0
    pairs = PAIR_RE.findall(m.group(1))
    if not pairs:
        return body, 0, 0
    index = {local: i for i, (_, local) in enumerate(pairs)}
    full = (1 << len(pairs)) - 1

    body = NULL_RE.sub(r"} else { (void)NW_F; nwii::runtime::note_null_call(\1, ctx.lr); }", body)

    labels = list(LABEL_RE.finditer(body))
    if not labels:
        return body, 0, 0
    names = [l.group(1) for l in labels]
    starts = [l.end() for l in labels]
    ends = [l.start() for l in labels[1:]] + [len(body)]
    pos_of = {n: i for i, n in enumerate(names)}

    def bit(name):
        return 1 << index[name] if name in index else 0

    def scan(i, state, sites=None, edges=None):
        text = body[starts[i]:ends[i]]
        depth = 0
        last = 0
        for e in EVENT_RE.finditer(text):
            seg = text[last:e.start()]
            depth += seg.count("{") - seg.count("}")
            last = e.start()
            kind = e.lastgroup
            if kind == "bare":
                # Function exits (blr, tail calls, abnormal paths): the
                # context needs only what differs from it.
                if sites is not None:
                    sites.append((starts[i] + e.start() + 6, state))
            elif kind in ("call", "ind", "poll"):
                if sites is not None:
                    sites.append((starts[i] + e.start() + 1, state))
                if kind == "call" and depth == 0:
                    state = 0
                elif kind == "ind" and depth == 1:
                    state = 0
            elif kind == "goto":
                if edges is not None:
                    edges.append((e.group("goto"), state))
            elif kind == "psq":
                for n in PSQ_ARGS_RE.search(e.group(0)).groups():
                    state |= bit(n)
            else:
                state |= bit(e.group(kind))
        return state

    n = len(names)
    inn = [None] * n
    inn[0] = 0
    # Re-entry targets of the switch start clean: nothing to add.
    work = list(range(n))
    in_work = [True] * n
    while work:
        i = work.pop(0)
        in_work[i] = False
        if inn[i] is None:
            continue
        edges = []
        out = scan(i, inn[i], edges=edges)
        succ = [(i + 1, out)] if i + 1 < n else []
        for tgt, st in edges:
            j = pos_of.get(tgt)
            if j is not None:
                succ.append((j, st))
        for j, st in succ:
            old = inn[j]
            new = st if old is None else (old | st)
            if new != old:
                inn[j] = new
                if not in_work[j]:
                    in_work[j] = True
                    work.append(j)

    sites = []
    for i in range(n):
        scan(i, inn[i] if inn[i] is not None else full, sites=sites)

    out = []
    last = 0
    saved = 0
    for pos, state in sorted(sites):
        assert body[pos:pos + 4] == "NW_F"
        stores = [f"{ctxe} = {loc}" for k, (ctxe, loc) in enumerate(pairs) if state >> k & 1]
        saved += len(pairs) - len(stores)
        out.append(body[last:pos])
        out.append("(" + ", ".join(stores + ["0"]) + ")" if stores else "(void)0")
        last = pos + 4
    out.append(body[last:])
    return "".join(out), len(sites), saved


def main():
    export = Path(sys.argv[1])
    total_sites = total_saved = 0
    for path in sorted(export.glob("output_*.cpp")):
        text = path.read_text(encoding="utf-8")
        if MARK in text:
            continue
        pieces = []
        last = 0
        for m in FUNC_RE.finditer(text):
            new_body, sites, saved = process_function(m.group(2))
            total_sites += sites
            total_saved += saved
            pieces.append(text[last:m.start(2)])
            pieces.append(new_body)
            last = m.end(2)
        pieces.append(text[last:])
        path.write_text(MARK + "".join(pieces), encoding="utf-8")
    print(f"lazy_flush: {total_sites} call sites, {total_saved} register stores removed")


if __name__ == "__main__":
    main()
