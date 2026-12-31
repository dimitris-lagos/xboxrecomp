"""
Drop the register copies nobody reads in a tree of the reg_cache pass.

After reg_cache every call stores the registers a function names to the
globals and loads them all again, and every entry and return does the same. Most
of those copies are dead: a callee overwrites eax before reading it, a caller
does not look at ecx after a call, and the SSE registers hardly ever carry a
value from one function to another.

This pass finds out which do. It solves register liveness over the whole tree:
inside each function over its jumps, and between functions over the direct
calls, so no calling convention is assumed (link-time code generation passes
values in any register). A function is summed up as what it reads and what it
may hand through unchanged, so that what one caller wants back does not count
for the others. Then each store, load and entry copy keeps only the live ones.

What cannot be seen is taken as reading everything:
  - an indirect call reads the general registers, and the SSE and MMX registers
    any function reads at entry whose address occurs in the image (--image; all
    functions without it). Those functions in turn may return to an indirect
    call;
  - functions the project writes by hand (--manual), and the lifted functions
    those refer to: the general registers, both ways. A wrapper (the lifted function
    kept as sub_X_gen) reads what that one reads. Hand-written code that puts
    something in an SSE register for a lifted function is not supported;
  - functions left on the globals: the general registers, those they name, and
    what the functions they call read.

Run it after the other passes over the tree (host_sse, x87_locals).

    py -3 -m tools.recomp.reg_liveness --gen <dir> --image <xbe> --manual <c> [...]
"""

import argparse
import os
import re
import struct
import sys

MARK = "#define RECOMP_REG_LIVENESS"
GPR = ("eax", "ecx", "edx", "ebx", "esi", "edi")
REGS = GPR + tuple("xmm%d" % i for i in range(8)) + tuple("mm%d" % i for i in range(8))
BIT = {r: 1 << i for i, r in enumerate(REGS)}
# an SSE register is followed as two: its low float (BIT) and the other three
# (HIGH), because the scalar instructions leave those as they were
HIGH = {r: 1 << (len(REGS) + int(r[3])) for r in REGS if r.startswith("xmm")}
ALL = (1 << (len(REGS) + 8)) - 1
ALL_GPR = (1 << len(GPR)) - 1
_FUNC = re.compile(r"^void (sub_\w+)\(void\)\s*$")
_NAME = re.compile(r"\b(?:%s)\b" % "|".join(REGS))
_DEF = re.compile(r"\s*\{?\s*(%s) = (?!=)(.*)$" % "|".join(REGS), re.S)
_LOW = re.compile(r"(?:XMN_GET\(|XMN_FCMP_REG\(|XMN_STORE_SS(?:_STACK)?\([^;]*, |_mm_cvtt?ss_si32\(|_mm_sqrt_ss\()(xmm\d)\)")
_SCALAR = re.compile(r"(XMN_[A-Z]+_SS|_mm_move_ss|_mm_cvtsi32_ss)\((xmm\d), (.*)\)", re.S)
_POP = re.compile(r"\s*POP32\(esp, (\w+)\)\s*$")
_GOTO = re.compile(r"\bgoto (loc_\w+);")
_LABEL = re.compile(r"^(loc_\w+)\s*:")
_COMMENT = re.compile(r"/\*.*?\*/")
_SYNC = re.compile(r"\{ RECOMP_REGS_STORE\(\); (.*?) RECOMP_REGS_LOAD\(\); \}")
# in a function that names no register: nothing to store around a call
_BARE = re.compile(r"(sub_\w+\(\);|RECOMP_(?:ABI_CALL|ICALL\w*|ITAIL\w*)\(.*?\);)(\s*return;)?|\breturn;")
_LEAVE = re.compile(r"\{ RECOMP_REGS_STORE\(\); (.*?)return; \}")
_DIRECT = re.compile(r"^(?:RECOMP_ABI_CALL\(0x[0-9A-F]+u, (sub_\w+)\);|(sub_\w+)\(\);)\s*$")
_EDGE = re.compile(r"^RECOMP_BACK_EDGE\((0x[0-9A-F]+u)\);\s*$")
_SELF_ZERO = re.compile(r"\s*\w*XOR\w*\((\w+), (\w+)\)")
_INDIRECT = re.compile(r"^RECOMP_(?:ICALL|ITAIL)\w*\(")

PLAIN, CALL, LEAVE = range(3)


def _reads(text, low=False):
    """The registers text reads; low: only the low float of SSE ones."""
    mask = 0
    if not low:
        for reg in _LOW.findall(text):
            mask |= BIT[reg]
        text = _LOW.sub(lambda m: m.group(0)[:m.start(1) - m.start(0)], text)
    for reg in _NAME.findall(text):
        mask |= BIT[reg] | (0 if low else HIGH.get(reg, 0))
    return mask


def _effects(text, top):
    """(read, written) register masks of a line's statements."""
    use = wrote = 0
    sure = top and not re.search(r"\b(if|for|while|else)\b", text)
    for s in text.split(";"):
        m = _DEF.match(s) if sure else None
        if m:
            reg, value = m.group(1), m.group(2)
            read, out = None, BIT[reg] | HIGH.get(reg, 0)
            c = _SCALAR.match(value)
            z = _SELF_ZERO.match(value)
            if c and c.group(2) == reg:             # the low float alone changes
                out = BIT[reg]
                read = _reads(c.group(3), True) | (BIT[reg] if c.group(1).startswith("XMN") else 0)
            elif z and z.group(1) == z.group(2):    # xor reg, reg: a zero
                read = 0
            else:
                read = _reads(value)
        else:
            m = _POP.match(s) if sure else None
            if m and m.group(1) in BIT:
                read, out = 0, BIT[m.group(1)]
            else:
                read, out = _reads(s), 0
        use |= read & ~wrote
        wrote |= out
    return use, wrote


def _open(text):
    """Whether what follows text on its line may be skipped."""
    return bool(re.search(r"\b(if|else|for|while|case)\b", text)) or text.count("(") < text.count(")")


def _target(inner):
    """A call's function, "*" an indirect call, "|" a loop edge, "?" unknown."""
    if _EDGE.match(inner):
        return "|"
    d = _DIRECT.match(inner)
    return (d.group(1) or d.group(2)) if d else "*" if _INDIRECT.match(inner) else "?"


class Function:
    """One generated function as nodes: (kind, use, def, target, successors)."""

    def __init__(self, name, lines, cached):
        self.name, self.cached = name, cached
        self.nodes, self.sites = [], {}
        # per node, its plain parts in order: (line, use, def, whole). whole: the
        # line is this part alone; else it is what a line does before its call
        # or return (line None: what follows a call on its line)
        self.pieces = []
        self.entry = self.leave = 0
        self.use = self.through = 0     # what it reads; what may pass through it
        self.live = []
        self.calls, self.calls_indirect = set(), False
        if cached:
            self._parse(lines)
        else:
            text = _COMMENT.sub("", "\n".join(lines))
            self.calls = set(re.findall(r"\bsub_\w+", text))
            for reg in re.findall(r"\bx?mm\d\b", text):
                self.use |= BIT[reg] | HIGH.get(reg, 0)
            self.calls_indirect = bool(re.search(r"\bRECOMP_I(CALL|TAIL)", text))

    def _parse(self, lines):
        raw, blocks = [], []           # blocks: is each open brace's block conditional
        plain = {}                     # index in raw -> (line, the line is that entry alone)
        for at, line in enumerate(lines):
            text = _COMMENT.sub("", line)
            if text.startswith("#") or re.search(r"\br_\w+ = (?:g_|XMN_FROM)", text):
                continue
            m = _LABEL.match(text)
            label = m.group(1) if m else None
            if m:
                text = text[m.end():]
            top = not any(blocks)
            opened = text.count("{") - text.count("}")
            if opened > 0:
                blocks += [_open(text)] * opened
            elif opened:
                del blocks[opened:]
            gotos = _GOTO.findall(text)
            m = _SYNC.search(text)
            if m:
                inner = m.group(1).strip()
                before = _effects(text[:m.start()] + ";", top)
                conditional = not top or _open(text[:m.start()])
                raw.append((PLAIN, before[0], 0 if conditional else before[1], None, label, [], True, None))
                plain[len(raw) - 1] = (at, False)
                target = _target(inner)
                goes_on = not gotos or conditional
                raw.append((CALL, 0, 0, target, None, gotos, goes_on, at))
                if conditional and target != "|":   # goes on if it does not call
                    raw[-1] = (CALL, 0, 0, target, None, gotos, True, at)
                tail = text[m.end():]
                if _NAME.search(tail):
                    use, wrote = _effects(tail, False)
                    raw.append((PLAIN, use, wrote, None, None, [], True, None))
                continue
            m = _LEAVE.search(text)
            if m or text.strip() == "RECOMP_REGS_STORE();":
                inner = m.group(1).strip() if m else ""
                before = _effects(text[:m.start()] if m else "", top)
                conditional = not top or bool(m and _open(text[:m.start()]))
                target = _target(inner) if inner else None
                raw.append((PLAIN, before[0], 0 if conditional else before[1], None, label, [], True, None))
                plain[len(raw) - 1] = (at, False)
                raw.append((LEAVE, 0, 0, target, None, gotos, conditional, at))
                continue
            m = _BARE.search(text)
            if m:
                before = _effects(text[:m.start()], top)
                conditional = not top or _open(text[:m.start()])
                raw.append((PLAIN, before[0], 0 if conditional else before[1], None, label, [], True, None))
                plain[len(raw) - 1] = (at, False)
                target = _target(m.group(1)) if m.group(1) else None
                if m.group(1) and not m.group(2):
                    raw.append((CALL, 0, 0, target, None, gotos, True, None))
                else:
                    raw.append((LEAVE, 0, 0, target, None, gotos, conditional, None))
                continue
            if re.search(r"\bsub_\w+\(|\breturn\b|RECOMP_(ABI|ICALL|ITAIL|REGS)", text):
                raise ValueError("%s: not understood: %s" % (self.name, text.strip()))
            use, wrote = _effects(text, top)
            stops = top and bool(re.match(r"\s*(\{ )?(RECOMP_BACK_EDGE\(\w+\); )?goto ", text))
            raw.append((PLAIN, use, wrote, None, label, gotos, not stops, None))
            plain[len(raw) - 1] = (at, True)
        # join straight runs
        where, nodes, open_run = {}, [], False
        pieces = []
        for k, (kind, use, wrote, target, label, gotos, goes_on, at) in enumerate(raw):
            if label:
                where[label] = len(nodes)
                open_run = False
            if kind == PLAIN and open_run and nodes:
                n = nodes[-1]
                n[1] |= use & ~n[2]
                n[2] |= wrote
                n[4], n[5] = gotos, goes_on
                pieces[-1].append(plain.get(k, (None, False)) + (use, wrote))
            else:
                nodes.append([kind, use, wrote, target, gotos, goes_on, at])
                pieces.append([plain.get(k, (None, False)) + (use, wrote)] if kind == PLAIN else [])
            open_run = kind == PLAIN and not gotos and goes_on
        count = len(nodes)
        self.nodes = []
        for i, (kind, use, wrote, target, gotos, goes_on, at) in enumerate(nodes):
            after = [where[g] for g in gotos if g in where]
            if goes_on and i + 1 < count:
                after.append(i + 1)
            self.nodes.append((kind, use, wrote, target, after, at))
        self.live = [0] * count
        self.pieces = pieces

    def solve(self, entry_of, leave):
        """Live registers before each node with leave live at the returns."""
        nodes = self.nodes
        live = [0] * len(nodes)
        changed = True
        while changed:
            changed = False
            for i in range(len(nodes) - 1, -1, -1):
                kind, use, wrote, target, after, _ = nodes[i]
                out = 0
                for a in after:
                    out |= live[a]
                if kind == PLAIN:
                    now = use | (out & ~wrote)
                elif kind == CALL:
                    now = use | entry_of(target, out)
                else:
                    now = out | (entry_of(target, leave) if target else leave)
                if now != live[i]:
                    live[i] = now
                    changed = True
        return live

    def after(self, i):
        out = 0
        for a in self.nodes[i][4]:
            out |= self.live[a]
        return out

    def line_liveness(self):
        """{line: registers live after it}, for the lines that are one plain entry."""
        out = {}
        for i, pieces in enumerate(self.pieces):
            live = self.after(i)
            for at, whole, use, wrote in reversed(pieces):
                if whole:
                    out[at] = live
                live = use | (live & ~wrote)
        return out



class Tree:
    lanes = ((1 << len(REGS)) - 1) & ~ALL_GPR   # the low floats and MMX

    def __init__(self, functions, taken, by_hand, pointers_pass_sse=True):
        self.f = functions          # name -> Function
        self.taken = taken          # names an indirect call may reach
        self.by_hand = by_hand      # names the hand-written code refers to
        self.through_pointer = ALL if pointers_pass_sse else ALL_GPR
        self.indirect_entry = ALL_GPR   # what a call through a pointer may read
        self.indirect_after = ALL_GPR   # and leave: the runtime calls guest code as well

    def callee(self, target):
        return self.f.get(target) or self.f.get(target + "_gen")    # a wrapper written by hand

    def entry_of(self, target, out):
        if target == "|":
            return out
        if target == "*":
            return self.indirect_entry | (out & self.through_pointer)
        f = self.f.get(target)
        if f is None:
            f = self.f.get(target + "_gen")
            return ALL_GPR | out | (f.use if f else 0)
        return f.use | (out & f.through)

    def _targets(self, f):
        return f.calls | ({"*"} if f.calls_indirect else set())

    def solve(self):
        callers = {}
        for f in self.f.values():
            if not f.cached:
                f.use |= ALL_GPR
            for n in self._targets(f) | {n[3] for n in f.nodes if n[3]}:
                callers.setdefault(n, set()).add(f.name)
                callers.setdefault(n + "_gen", set()).add(f.name)
        # what each function reads, and what it hands through
        rounds, work = 0, set(self.f)
        while work:
            rounds += 1
            todo, work = work, set()
            for name in todo:
                f = self.f[name]
                if f.cached:
                    use = (f.solve(self.entry_of, 0) or [0])[0]
                    through = (f.solve(self.entry_of, ALL) or [ALL])[0]
                else:
                    use, through = f.use, ALL
                    for n in self._targets(f):
                        use |= self.entry_of(n, 0)
                if (use, through) == (f.use, f.through):
                    continue
                f.use, f.through = use, through
                work |= callers.get(name, set())
                if name in self.taken:
                    # the upper floats alone are what a scalar instruction
                    # left over, not an argument
                    low = use & ((1 << len(REGS)) - 1)
                    read = (low | (use & (low >> len(GPR) << len(REGS)))) & self.through_pointer
                    if read & ~self.indirect_entry:
                        self.indirect_entry |= read
                        work |= callers.get("*", set())
        # what is wanted back from each, from the callers down
        for f in self.f.values():
            if f.name in self.by_hand or f.name.endswith("_gen"):
                f.leave |= ALL_GPR
            if f.name in self.taken:
                f.leave |= self.indirect_after
        work = set(self.f)
        while work:
            rounds += 1
            todo, work = work, set()
            for name in todo:
                f = self.f[name]
                if f.cached:
                    f.live = f.solve(self.entry_of, f.leave)
                    f.entry = f.live[0] if f.live else f.leave
                    wanted = [(n[3], f.leave if n[0] == LEAVE else f.after(i))
                              for i, n in enumerate(f.nodes) if n[0] != PLAIN and n[3]]
                else:
                    f.entry = f.use | f.leave
                    wanted = [(n, f.entry) for n in self._targets(f)]
                for target, out in wanted:
                    if target == "*":
                        out &= self.through_pointer
                        if out & ~self.indirect_after:
                            self.indirect_after |= out
                            for t in self.taken:
                                if out & ~self.f[t].leave:
                                    self.f[t].leave |= out
                                    work.add(t)
                        continue
                    g = self.callee(target)
                    if g and out & ~g.leave:
                        g.leave |= out
                        work.add(g.name)
        return rounds


def _names(mask, named):
    return [r for r in REGS if (BIT[r] | HIGH.get(r, 0)) & mask and r in named]


def _store(regs):
    return "".join("XMN_TO_GLOBAL(g_%s, r_%s); " % (r, r) if r in _store.sse else
                   "g_%s = r_%s; " % (r, r) for r in regs) + _store.esp


def _load(regs):
    return "".join("r_%s = XMN_FROM_GLOBAL(g_%s); " % (r, r) if r in _store.sse else
                   "r_%s = g_%s; " % (r, r) for r in regs) + _load.esp


_store.sse = frozenset()
_store.esp = _load.esp = ""


def rewrite(f, lines, tree, stats):
    """The function's lines with only the live copies."""
    named = set(re.findall(r"\br_(\w+) = (?:XMN_FROM_GLOBAL\()?g_\1\b", "\n".join(lines)))
    host = any("XMN_FROM_GLOBAL" in line for line in lines[:12])
    _store.sse = frozenset(r for r in REGS if r.startswith("xmm")) if host else frozenset()
    _store.esp = "g_esp = r_esp;" if "esp" in named else ""
    _load.esp = "r_esp = g_esp;" if "esp" in named else ""
    out = list(lines)
    for i, (kind, _, _, target, _, at) in enumerate(f.nodes):
        if at is None:
            continue
        line = out[at]
        if kind == CALL:
            after = f.after(i)
            before = tree.entry_of(target, after)
            s, l = _names(before, named), _names(after, named)
            if target == "|":           # only a requested hand-over leaves the function
                m = _SYNC.search(line)
                out[at] = (line[:m.start()] + "if (RECOMP_BACK_EDGE_PENDING()) { " + _store(s)
                           + " xbox_GuestCpuPreempt(" + _EDGE.match(m.group(1)).group(1) + "); "
                           + _load(l) + " }" + line[m.end():])
                stats[0] += 2 * len(named & set(REGS))
                continue
            line = line.replace("RECOMP_REGS_STORE();", _store(s), 1)
            line = line.replace("RECOMP_REGS_LOAD();", _load(l), 1)
            stats[0] += 2 * len(named & set(REGS))
            stats[1] += len(s) + len(l)
        else:
            s = _names(tree.entry_of(target, f.leave) if target else f.leave, named)
            line = line.replace("RECOMP_REGS_STORE();", _store(s), 1)
            stats[0] += len(named & set(REGS))
            stats[1] += len(s)
        out[at] = line
    for k, line in enumerate(out[:40]):
        if re.match(r"\s*(uint32_t r_|__m128 r_xmm|Recomp(Xmm|Mmx) r_)", line):
            def entry(m):
                stats[0] += 1
                if m.group(1) == "esp" or BIT.get(m.group(1), ALL) & f.entry:
                    stats[1] += 1
                    return m.group(0)
                return "r_%s = 0" % m.group(1)
            if line.lstrip().startswith("uint32_t"):
                out[k] = re.sub(r"\br_(\w+) = g_\1\b", entry, line)
            elif line.lstrip().startswith("__m128"):
                reg = re.search(r"r_(xmm\d)", line).group(1)
                stats[0] += 1
                if (BIT[reg] | HIGH[reg]) & f.entry:
                    stats[1] += 1
                else:
                    out[k] = re.sub(r"XMN_FROM_GLOBAL\(\w+\)", "_mm_setzero_ps()", line)
    return out


def read_tree(texts):
    """{file: text} -> ({name: Function}, {name: (file, first, last)})"""
    functions, where = {}, {}
    for name in sorted(texts):
        lines = texts[name]
        cached, i = True, 0
        while i < len(lines):
            if lines[i].startswith("#define esp "):
                cached = lines[i] != "#define esp g_esp"
            m = _FUNC.match(lines[i])
            if m and lines[i + 1] == "{":
                end = i + 1
                while lines[end] != "}":
                    end += 1
                functions[m.group(1)] = Function(m.group(1), lines[i + 2:end], cached)
                where[m.group(1)] = (name, i + 2, end)
                i = end
            i += 1
    return functions, where


def address_taken(image, names):
    """Functions whose address is a 32-bit word anywhere in the image."""
    by_addr = {int(n[4:12], 16): n for n in names}
    low, high = min(by_addr), max(by_addr)
    found = set()
    for k in range(4):
        body = image[k:k + (len(image) - k) // 4 * 4]
        for (v,) in struct.iter_unpack("<I", body):
            if low <= v <= high and v in by_addr:
                found.add(by_addr[v])
    return found


def analyse(texts, image=None, manual=(), pointers_pass_sse=True):
    """{file: lines} -> (functions, where, tree, rounds), the tree solved.

    image: the executable's bytes, or None for every function's address taken;
    manual: paths of the project's C files that refer to lifted functions."""
    functions, where = read_tree(texts)
    taken = set(functions) if image is None else address_taken(image, functions)
    by_hand = set()
    for path in manual:
        with open(path, encoding="utf-8", errors="replace") as f:
            by_hand |= set(re.findall(r"\bsub_[0-9A-F]{8}(?:_gen)?\b", f.read()))
    tree = Tree(functions, taken, by_hand, pointers_pass_sse)
    return functions, where, tree, tree.solve()


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("--gen", required=True, help="generated code directory after reg_cache, changed in place")
    ap.add_argument("--image", help="the executable, to find the functions whose address is taken")
    ap.add_argument("--no-sse-through-pointers", action="store_true",
                    help="SSE and MMX registers carry nothing into or out of a call through a pointer (true "
                         "of compiled code, the linker changes the convention only of functions whose "
                         "address is not taken; a title's own assembler may differ)")
    ap.add_argument("--manual", nargs="*", default=[], help="the project's C files that refer to lifted functions")
    args = ap.parse_args()
    texts = {}
    for name in sorted(os.listdir(args.gen)):
        if re.fullmatch(r"recomp_\d+\.c", name):
            with open(os.path.join(args.gen, name), encoding="utf-8", newline="") as f:
                text = f.read().replace("\r\n", "\n")
            if MARK in text:
                sys.exit("already done: " + name)
            texts[name] = text.split("\n")
    image = None
    if args.image:
        with open(args.image, "rb") as f:
            image = f.read()
    functions, where, tree, rounds = analyse(texts, image, args.manual, not args.no_sse_through_pointers)
    taken = tree.taken
    stats = [0, 0]
    for name, f in functions.items():
        if f.cached:
            file, first, last = where[name]
            texts[file][first:last] = rewrite(f, texts[file][first:last], tree, stats)
    for name, lines in texts.items():
        text = "\n".join(lines).replace("#define RECOMP_REG_CACHE", MARK + "\n#define RECOMP_REG_CACHE", 1)
        with open(os.path.join(args.gen, name), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    print("%d functions, %d with their address taken, %d rounds; register copies %d -> %d"
          % (len(functions), len(taken), rounds, stats[0], stats[1]))
    found = [n for n in sorted(taken) if functions[n].use & tree.lanes]
    print("%d of those read an SSE or MMX register: %s" % (len(found), " ".join(found[:40])))
    print("an indirect call may read: " + " ".join(_names(tree.indirect_entry, set(REGS))))


if __name__ == "__main__":
    main()
