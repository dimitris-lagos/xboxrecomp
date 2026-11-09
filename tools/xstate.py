"""Read a state snapshot (src/kernel/recomp_snapshot.c) as call chains.

A snapshot holds, for every guest thread, the host return addresses of its
call stack. Every lifted function is a C function named after its guest
address, so the linker map turns those addresses back into guest functions:
the chain the title actually took, with the runtime's own frames (the kernel
bridge, the fiber switch) where they sit. A names file adds the names an
analysis has given those functions.

    py -3 tools/xstate.py snapshot-001-stall.json --map <game>.map
        [--names names.json ...] [--functions functions.json]
        [--kernel-source src/kernel/kernel_bridge.c] [--words N]
    py -3 tools/xstate.py earlier.json later.json --map <game>.map ...

With two snapshots it also says, per thread and fiber, what moved between
them and what did not -- the stuck one is usually the answer.

--names takes JSON in any of these shapes: {"0x00012345": "Name"}; a list of
{"entry"|"start": "0x...", "name": "..."} (tools/disasm functions.json, a
Ghidra export); or an object with such a list under "functions". Generic
names (sub_*, FUN_*) are ignored. --functions (tools/disasm functions.json,
start/end) also enables a scan of each guest stack for return addresses, as
tools/stackwalk.py does for a crash dump: the only chain a suspended fiber
without host frames has.
"""

import argparse
import bisect
import json
import os
import re
import sys

PREFERRED_RE = re.compile(r"Preferred load address is ([0-9A-Fa-f]+)")
# " 0001:000012a0       sub_00268B30   00000001400022a0 f   recomp_manual.obj"
MAP_SYM_RE = re.compile(r"^\s+[0-9A-Fa-f]{4}:[0-9A-Fa-f]{8}\s+(\S+)\s+([0-9A-Fa-f]{16})\s+f\s")
GUEST_SYM_RE = re.compile(r"^sub_([0-9A-Fa-f]{8})(?:_gen)?$")
ORDINAL_RE = re.compile(r"case\s+(\d+):\s*return\s+\d+;\s*/\*\s*(\w+)")
GENERIC_NAME_RE = re.compile(r"^(sub|FUN|LAB|thunk_FUN)_[0-9A-Fa-f]+$")

DEFAULT_KERNEL_SOURCE = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                     os.pardir, "src", "kernel", "kernel_bridge.c")


def num(v):
    return int(v, 0) if isinstance(v, str) else int(v)


class LinkerMap:
    """Function symbols of an MSVC linker map, by address."""

    def __init__(self, path):
        self.preferred = 0x140000000
        syms = []
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = PREFERRED_RE.search(line)
                if m:
                    self.preferred = int(m.group(1), 16)
                    continue
                m = MAP_SYM_RE.match(line)
                if m:
                    syms.append((int(m.group(2), 16), m.group(1)))
        syms.sort()
        self.addrs = [a for a, _ in syms]
        self.names = [n for _, n in syms]

    def lookup(self, addr, module_base):
        """The function symbol covering a runtime address, or None."""
        va = addr - module_base + self.preferred if module_base else addr
        i = bisect.bisect_right(self.addrs, va) - 1
        if i < 0 or va - self.addrs[i] > 0x400000:
            return None
        return self.names[i]


def load_names(paths):
    names = {}
    for path in paths or []:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
        if isinstance(data, dict) and isinstance(data.get("functions"), list):
            data = data["functions"]
        if isinstance(data, dict):
            items = data.items()
        else:
            items = ((e.get("entry", e.get("start")), e.get("name")) for e in data
                     if isinstance(e, dict))
        for addr, name in items:
            if addr is None or not name or GENERIC_NAME_RE.match(name):
                continue
            names[num(addr)] = name
    return names


def load_functions(path):
    if not path:
        return [], []
    with open(path, encoding="utf-8") as f:
        funcs = sorted((num(e["start"]), num(e["end"])) for e in json.load(f))
    return funcs, [s for s, _ in funcs]


def load_ordinals(path):
    names = {}
    if path and os.path.exists(path):
        with open(path, encoding="utf-8", errors="replace") as f:
            for m in ORDINAL_RE.finditer(f.read()):
                names.setdefault(int(m.group(1)), m.group(2))
    return names


class Reader:
    def __init__(self, args):
        self.map = LinkerMap(args.map)
        self.names = load_names(args.names)
        self.funcs, self.starts = load_functions(args.functions)
        self.ordinals = load_ordinals(args.kernel_source)
        self.words = args.words

    def guest_name(self, va):
        name = self.names.get(va)
        return f"sub_{va:08X} {name}" if name else f"sub_{va:08X}"

    def guest_containing(self, va):
        """The guest function a return address lies inside (not at its entry)."""
        i = bisect.bisect_right(self.starts, va) - 1
        if i < 0:
            return None
        start, end = self.funcs[i]
        if start < va < end:
            return start
        return None

    def frame_lines(self, frames, module_base):
        """Host frames as lines; consecutive runtime frames are folded."""
        out, runtime = [], []

        def flush():
            if runtime:
                out.append("    [runtime] " + " < ".join(runtime))
                runtime.clear()

        for raw in frames:
            addr = num(raw)
            sym = self.map.lookup(addr, module_base)
            m = GUEST_SYM_RE.match(sym) if sym else None
            if m:
                flush()
                out.append("    " + self.guest_name(int(m.group(1), 16)))
            elif sym:
                runtime.append(sym)
            else:
                runtime.append(f"<0x{addr:X}>")
        flush()
        return out

    def stack_scan(self, stack):
        """Return addresses into known guest functions on a guest stack."""
        if not self.funcs or not stack:
            return []
        esp = num(stack["esp"])
        out = []
        for i, w in enumerate(stack.get("words", [])[: self.words]):
            fn = self.guest_containing(num(w))
            if fn is not None:
                out.append(f"    [esp+0x{i * 4:X}] 0x{num(w):08X} in {self.guest_name(fn)}")
        if not out:
            return []
        return [f"  guest stack scan from 0x{esp:08X}:"] + out

    def ordinal_name(self, ordinal):
        return self.ordinals.get(ordinal, f"ordinal {ordinal}")

    def nesting_line(self, levels):
        """What the thread is inside, outermost first: kernel calls and the
        guest code they called back into ([guest])."""
        if not levels:
            return None
        parts = [self.ordinal_name(lv["ordinal"]) if lv["ordinal"] else "[guest]" for lv in levels]
        return "  via " + " > ".join(parts)

    def kernel_line(self, call):
        if not call:
            return "running guest code (not in a kernel call)"
        ordinal = call["ordinal"]
        name = self.ordinal_name(ordinal)
        caller = num(call["caller"])
        site = self.guest_containing(caller)
        where = f" in {self.guest_name(site)}" if site is not None else ""
        args = ", ".join(call.get("args", []))
        return (f"in {name} (ordinal {ordinal}) for {call['ms'] / 1000:.1f} s, "
                f"called from 0x{caller:08X}{where}; args {args}")

    def report(self, snap):
        base = num(snap.get("module_base", "0"))
        lines = [
            f"snapshot #{snap['seq']} {snap['reason']}  uptime {snap['uptime_ms'] / 1000:.1f} s  "
            f"frames {snap['frames']} (none for {snap['ms_since_frame'] / 1000:.1f} s; "
            f"{snap['frame_ms_avg']} ms/frame, stall after {snap['stall_ms'] / 1000:.1f} s)",
        ]
        owner = snap.get("guest_cpu_owner_tid", 0)
        lines.append(f"guest CPU: {'held by tid ' + str(owner) if owner else 'free (or the lock is off)'}")
        recent = [self.guest_name(num(a)) if num(a) < 0x80000000 else a
                  for a in snap.get("icall_recent", []) if num(a)]
        if recent:
            lines.append("recent indirect calls (oldest first): " + ", ".join(recent[-8:]))
        if not snap.get("host_stacks", False):
            lines.append("(this host records no host call stacks)")
        for t in snap.get("threads", []):
            lines.append("")
            if not t.get("alive", True):
                lines.append(f"thread {t['tid']} {t.get('role') or '?'}: exited")
                continue
            lines.append(f"thread {t['tid']} {t.get('role') or '?'}: "
                         + self.kernel_line(t.get("kernel_call")))
            nesting = self.nesting_line(t.get("nesting"))
            if nesting:
                lines.append(nesting)
            regs = t.get("regs", {})
            lines.append("  regs: " + " ".join(f"{k}={v[2:]}" for k, v in regs.items()))
            chain = self.frame_lines(t.get("host_frames", []), base)
            if chain:
                lines.append("  call chain, innermost first:")
                lines.extend(chain)
            lines.extend(self.stack_scan(t.get("guest_stack")))
        fibers = snap.get("fibers", [])
        if fibers:
            lines.append("")
            lines.append(f"suspended fibers: {snap.get('fibers_suspended', len(fibers))}")
        for fb in fibers:
            kind = "a thread's own context" if fb.get("thread_context") else "fiber"
            lines.append(f"  {kind} at esp {fb['esp']}, last ran on tid {fb.get('owner_tid')}")
            chain = self.frame_lines(fb.get("host_frames", []), base)
            if chain:
                lines.append("  call chain at suspension, innermost first:")
                lines.extend(chain)
            lines.extend(self.stack_scan(fb.get("guest_stack")))
        return lines

    def diff(self, a, b):
        lines = ["", f"between #{a['seq']} and #{b['seq']} "
                     f"({(b['uptime_ms'] - a['uptime_ms']) / 1000:.1f} s, "
                     f"{b['frames'] - a['frames']} frame(s)):"]
        before = {t["tid"]: t for t in a.get("threads", [])}
        for t in b.get("threads", []):
            old = before.get(t["tid"])
            if old is None:
                lines.append(f"  thread {t['tid']}: new")
                continue
            moved = []
            if t.get("kernel_calls") != old.get("kernel_calls"):
                moved.append(f"{t['kernel_calls'] - old['kernel_calls']} kernel call(s)")
            if t.get("host_frames") != old.get("host_frames"):
                moved.append("call stack changed")
            if t.get("regs") != old.get("regs"):
                moved.append("registers changed")
            verdict = ", ".join(moved) if moved else "NOTHING MOVED (stuck)"
            lines.append(f"  thread {t['tid']} {t.get('role') or '?'}: {verdict}")
        fa = {f["esp"] for f in a.get("fibers", [])}
        for f in b.get("fibers", []):
            lines.append(f"  fiber at esp {f['esp']}: "
                         + ("still suspended there" if f["esp"] in fa else "suspended since"))
        return lines


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("snapshots", nargs="+", help="one snapshot, or two to compare")
    ap.add_argument("--map", required=True, help="the game executable's linker map (/MAP)")
    ap.add_argument("--names", action="append", help="JSON with names for guest functions (repeatable)")
    ap.add_argument("--functions", help="tools/disasm functions.json, for the guest stack scan")
    ap.add_argument("--kernel-source", default=DEFAULT_KERNEL_SOURCE,
                    help="kernel_bridge.c, for kernel ordinal names (default: this checkout's)")
    ap.add_argument("--words", type=int, default=128, help="guest stack words to scan (default 128)")
    args = ap.parse_args(argv)
    if len(args.snapshots) > 2:
        ap.error("give one snapshot, or two to compare")

    reader = Reader(args)
    snaps = []
    for path in args.snapshots:
        with open(path, encoding="utf-8") as f:
            snaps.append(json.load(f))
    out = []
    for i, snap in enumerate(snaps):
        if i:
            out.append("")
            out.append("=" * 72)
        out.extend(reader.report(snap))
    if len(snaps) == 2:
        out.extend(reader.diff(snaps[0], snaps[1]))
    sys.stdout.write("\n".join(out) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
