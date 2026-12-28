"""
Did every memory operand of sse_forms.py fold into its instruction?

A memory operand is written as a load of sixteen bytes that the compiler folds
into the scalar instruction. Where it does not fold, the listing has a MOVUPS
from guest memory instead: slow, and not forwarded from a store of four bytes.

Compile the tree twice with an assembly listing (cl /FA), once as it is and
once with /DRECOMP_SSE_MEM_OPERAND=0, which writes the same operands as loads
of four bytes. A function with more unaligned loads from guest memory in the
first listing has an operand that did not fold. Those functions are written
out for sse_forms.py --mem-fallback: "once" the first time (an address is a
memory operand once in the function), "none" if that was not enough.

    py -3 -m tools.recomp.sse_fold_check --on <listings> --off <listings>
        [--previous <file>] -o <file>

Exit status 1 if the output names a function the previous file did not hold
back that far: lift again with it, compile and check again.
"""

import argparse
import collections
import os
import re
import sys

ONCE, NONE = "once", "none"
# a load whose address names no symbol: not a host global, not a host local
_LOAD = re.compile(r"\bmovups\s+xmm\d, XMMWORD PTR (\[[^\]]+\])\s*(?:;.*)?$")
_PROC = re.compile(r"^_?(\w+)\s+PROC\b")
_ENDP = re.compile(r"^_?(\w+)\s+ENDP\b")


def loads(text):
    """{function: unaligned 16-byte loads from guest memory} of one listing."""
    out, name = collections.Counter(), None
    for line in text.split("\n"):
        if line[:1] not in ("\t", " ", ";", ""):
            m = _PROC.match(line)
            if m:
                name = m.group(1)
                out[name] += 0
                continue
            if _ENDP.match(line):
                name = None
                continue
        if name and "movups" in line and _LOAD.search(line):
            out[name] += 1
    return out


def read_listings(folder):
    out = collections.Counter()
    for name in sorted(os.listdir(folder)):
        if name.endswith(".asm"):
            with open(os.path.join(folder, name), encoding="utf-8", errors="replace") as f:
                out.update(loads(f.read()))
    return out


def decide(on, off, previous):
    """({function: level} to hold back, the functions that are new or go a level further)."""
    out, further = dict(previous), []
    for name in sorted(on):
        if name in off and on[name] > off[name] and previous.get(name) != NONE:
            out[name] = NONE if previous.get(name) == ONCE else ONCE
            further.append(name)
    return out, further


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("--on", required=True, help="folder of listings of the tree as it is")
    ap.add_argument("--off", required=True, help="folder of listings with RECOMP_SSE_MEM_OPERAND=0")
    ap.add_argument("--previous", help="the file the tree was lifted with, if any")
    ap.add_argument("-o", "--out", required=True, help="file to write, for sse_forms.py --mem-fallback")
    args = ap.parse_args()
    previous = {}
    if args.previous:
        with open(args.previous, encoding="utf-8") as f:
            previous = dict(line.split() for line in f if line.strip())
    on, off = read_listings(args.on), read_listings(args.off)
    missing = sorted(set(on) ^ set(off))
    out, further = decide(on, off, previous)
    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        f.writelines("%s %s\n" % (name, out[name]) for name in sorted(out))
    stuck = [n for n in on if n in off and on[n] > off[n] and previous.get(n) == NONE]
    print("%d functions in both listings, %d in one only; %d unaligned loads against %d; "
          "%d functions held back, %d of them new or further%s"
          % (len(set(on) & set(off)), len(missing), sum(on.values()), sum(off.values()), len(out), len(further),
             "; %d differ with no memory operand left: %s" % (len(stuck), " ".join(stuck[:8])) if stuck else ""))
    sys.exit(1 if further else 0)


if __name__ == "__main__":
    main()
