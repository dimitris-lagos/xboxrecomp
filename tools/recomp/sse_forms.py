"""
Scalar SSE instruction selection for hosts without SSE2, in a host_sse tree.

On a 32-bit host limited to SSE1 the compiler turns every scalar load
(_mm_load_ss) into three instructions, the middle one a slow one on an Athlon
XP, and compares floats through the x87. This pass rewrites the forms that
host_sse.py leaves so that the same guest instructions cost less. The results
are the same bits: every arithmetic instruction stays the one the guest has,
with the same operands in the same order.

  mem      the second operand of ADDSS, SUBSS, MULSS, DIVSS is read from
           memory by the instruction itself (XMN_MEM_SS): four bytes, as on
           the console, so a store before it is forwarded as before;
  comiss   COMISS and UCOMISS compare in the SSE registers (XMN_FCMP_*). The
           conditional jump right after the instruction takes its operands
           directly; a flag read anywhere else uses the two saved values;
  copy     MOVSS from memory whose value only goes to memory again, with the
           register dead afterwards, moves through an integer (XMN_COPY_*);
  rodata   MOVSS from a section the image maps read-only becomes MOVLPS
           (XMN_LOAD_SS_RO) where nothing reads the three upper floats, which
           MOVSS clears and MOVLPS does not.

A memory operand is a load of sixteen bytes in the C, which the compiler folds
into the instruction as long as nothing else uses the loaded value. Two loads
of one address with nothing between them that can change it are one value to
the compiler: it would load the sixteen bytes once into a register (MOVUPS),
which is slow and is not forwarded from a store of four bytes. So only one of
such a group becomes a memory operand (merged_operands). What the pass cannot
see (two expressions with one value) shows in the assembly: sse_fold_check.py
compares listings with the form on and off and writes the functions to hold
back, for --mem-fallback.

copy and rodata need to know what is read later. They use the analysis of
reg_liveness.py over the whole tree, so they take its arguments, and the pass
runs after host_sse and x87_locals and before reg_liveness. Line numbers stay
as they are but for one line at the top of each file.

Each form has a switch in templates/runtime/recomp_types.h (RECOMP_SSE_*) that
gives back the old instructions at compile time, and --without leaves it out
of the tree.

    py -3 -m tools.recomp.sse_forms --gen <dir> [--out <dir>] [--image <xbe>]
        [--manual <c> ...] [--no-sse-through-pointers] [--without copy,rodata]
        [--mem-fallback <file>]
"""

import argparse
import os
import re
import shutil
import sys

from tools.recomp import reg_liveness

MARK = "#define RECOMP_SSE_FORMS"
FORMS = ("mem", "comiss", "copy", "rodata")
_FUNC = re.compile(r"^(?:static\s+|RECOMP_NOINLINE\s+)*void\s+\w+\s*\(void\)\s*$")
_COMMENT = re.compile(r"/\*.*?\*/")
_MEM = re.compile(r"\b(XMN_(?:ADD|SUB|MUL|DIV)_SS\(xmm\d, )XMN_LOAD_SS(_STACK)?\(")
_FCMP_DECL = "float _fca = 0.0f, _fcb = 0.0f;"
_FCMP_SET = re.compile(r"^(\s*)_fca = XMN_GET\((xmm\d)\); _fcb = (?:XMN_GET\((xmm\d)\)|MEMF(_STACK)?\((.*)\));"
                       r" (/\* u?comiss \*/)$")
# the jump that follows the compare: the condition is the first thing evaluated
_FCMP_JUMP = re.compile(r"^(\s*if \()(!?)\(_fca (>=?) _fcb\)(\).*)$")
_FCMP_UNORD = re.compile(r"\(_fca != _fca \|\| _fcb != _fcb\)")
_FCMP_OP = re.compile(r"_fca (>=|<=|==|!=|>|<) _fcb")
_FCMP_NAME = {">": "GT", ">=": "GE", "<": "LT", "<=": "LE", "==": "EQ", "!=": "NE"}
# what may stay of the two variables once a function is rewritten
_FCMP_KNOWN = re.compile(r"XMN_FCMP_DECL;|\(void\)_fca; \(void\)_fcb;|XMN_FCMP_[A-Z]+\(_fca, _fcb\)"
                         r"|_fca = XMN_FCMP_REG\(xmm\d\); _fcb = ")
_LOAD = re.compile(r"^(\s*)(xmm\d) = XMN_LOAD_SS(_STACK)?\((.*)\); /\* movss \*/$")
_STORE = re.compile(r"^(\s*)XMN_STORE_SS(_STACK)?\((.*), (xmm\d)\); /\* movss \*/$")
# a line the straight run of a copy does not cross
_STOP = re.compile(r"\bgoto\b|\breturn\b|\bRECOMP_(?:REGS|ABI_CALL|ICALL|ITAIL|BACK_EDGE)|\bsub_\w+\("
                   r"|^\s*loc_\w+\s*:|^\s*#|[{}]|\b(?:if|else|switch|case|for|while|do)\b")
_CONST = re.compile(r"0x[0-9A-Fa-f]+|\d+")
_OPERAND = re.compile(r"\bXMN_(?:MEM_SS|FCMP_OP)(?:_STACK)?\(")
_GPR = "eax|ecx|edx|ebx|esi|edi|ebp|esp"
_REG_DEF = re.compile(r"\b(%s)\b\s*(?:[-+*/|&^]|<<|>>)?=(?!=)|&(%s)\b|\bPOP32\(esp, (%s)\)" % (_GPR, _GPR, _GPR))
_STORE_TO = re.compile(r"\b(?:XMN_STORE(?:U|_SS|_LOW|_HIGH)?|XMN_COPY_STORE)(?:_STACK)?\(")
_MEMORY = re.compile(r"\bS?MEM(?:8|16|32|64|F|D)(?:_STACK)?\(")
_ASSIGNS = re.compile(r"\s*(?:(?:[-+*/|&^]|<<|>>)?=(?!=)|\+\+|--)")
ONCE, NONE = "once", "none"
SECTION_WRITABLE = 0x00000001


def mem_operands(line):
    """XMN_op_SS(reg, XMN_LOAD_SS(addr)) with the load as a memory operand."""
    return _MEM.sub(r"\1XMN_MEM_SS\2(", line)


def compares(lines):
    """A function's lines with its float compares in SSE; unchanged if any use is not understood."""
    if not any(_FCMP_DECL in line for line in lines):
        return lines, 0
    out, count, direct = list(lines), 0, set()
    for i, line in enumerate(lines):
        m = _FCMP_SET.match(line)
        if not m:
            continue
        indent, a, b, stack, addr, comment = m.groups()
        a = "XMN_FCMP_REG(%s)" % a
        kept = "XMN_FCMP_REG(%s)" % b if b else "XMN_FCMP_MEM%s(%s)" % (stack or "", addr)
        operand = kept if b else "XMN_FCMP_OP%s(%s)" % (stack or "", addr)
        out[i] = "%s_fca = %s; _fcb = %s; %s" % (indent, a, kept, comment)
        count += 1
        j = _FCMP_JUMP.match(lines[i + 1]) if i + 1 < len(lines) else None
        if j:
            out[i + 1] = "%s%sXMN_FCMP_%s(%s, %s)%s" % (j.group(1), j.group(2), _FCMP_NAME[j.group(3)],
                                                       a, operand, j.group(4))
            direct.add(i + 1)
    for i, line in enumerate(out):
        if i in direct or "_fc" not in line:
            continue
        line = line.replace(_FCMP_DECL, "XMN_FCMP_DECL;")
        line = _FCMP_UNORD.sub("XMN_FCMP_UNORD(_fca, _fcb)", line)
        out[i] = _FCMP_OP.sub(lambda m: "XMN_FCMP_%s(_fca, _fcb)" % _FCMP_NAME[m.group(1)], line)
    for line in out:
        if re.search(r"\b_fc[ab]\b", _FCMP_KNOWN.sub("", _COMMENT.sub("", line))):
            return lines, 0
    return out, count


def _close(text, i):
    """Index of the parenthesis closing the one at i."""
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "(":
            depth += 1
        elif text[j] == ")":
            depth -= 1
            if not depth:
                return j
    raise ValueError("unbalanced: " + text)


def _first_argument(text, start):
    """The first argument of the call whose parenthesis opens at start - 1."""
    end = _close(text, start - 1)
    depth = 0
    for j in range(start, end):
        depth += (text[j] == "(") - (text[j] == ")")
        if text[j] == "," and not depth:
            return text[start:j]
    return text[start:end]


def _split(addr):
    """An address as (its terms without the constant, the constant)."""
    base, offset = [], 0
    for term in addr.split(" + "):
        term = term.strip()
        if re.fullmatch(r"-?(?:0x[0-9A-Fa-f]+|\d+)", term):
            offset += int(term, 0)
        else:
            base.append(term)
    return " + ".join(sorted(base)), offset


def _events(code):
    """What a line does to the addresses read so far: (operands, stores, registers set)."""
    operands = [_first_argument(code, m.end()) for m in _OPERAND.finditer(code)]
    stores = [_first_argument(code, m.end()) for m in _STORE_TO.finditer(code)]
    for m in _MEMORY.finditer(code):
        end = _close(code, m.end() - 1)
        if _ASSIGNS.match(code, end + 1) or code[:m.start()].rstrip().endswith(("++", "--")):
            stores.append(code[m.end():end])
    regs = {r for groups in _REG_DEF.findall(code) for r in groups if r}
    if "PUSH32(esp" in code or "POP32(esp" in code:
        regs.add("esp")
    if "PUSH32(esp" in code:
        stores.append("esp")
    return operands, stores, regs


def _kills(events, addr):
    """Whether a line's events may change what the address holds, as the compiler sees it."""
    _, stores, regs = events
    if any(re.search(r"\b%s\b" % reg, addr) for reg in regs):
        return True
    # the compiler tells two offsets from one base apart, and nothing else
    base, offset = _split(addr)
    return any(_split(s)[0] != base or _split(s)[1] == offset for s in stores)


def merged_operands(f, body, level=None):
    """Lines of body whose memory operand the compiler could merge with another one.

    The compiler loads an address once where two operands read it and nothing
    between them can have changed it: one after the other, or one in each arm
    of a branch (it moves the load in front of the branch), or one in a loop
    that stores nothing. So an operand owns the stretch of code that leads to
    it without a store through another base, a store to its address, a call or
    a new value of a register it names; two operands of one address whose
    stretches meet are one too many, and the later one is returned. What the
    pass does not recognise counts as changing nothing.

    f: the reg_liveness Function of body, for its jumps. level ONCE: an address
    is an operand once in the function; NONE: every operand is returned.
    """
    events = {}
    for i, line in enumerate(body):
        code = _COMMENT.sub("", line)
        if "(" in code or "=" in code:
            events[i] = _events(code)
    uses = sorted(i for i, e in events.items() if e[0])
    if level == NONE:
        return set(uses)
    if level == ONCE:
        seen, out = set(), set()
        for i in uses:
            if len(events[i][0]) > 1 or events[i][0][0] in seen:
                out.add(i)
            seen.update(events[i][0])
        return out
    before = [[] for _ in f.nodes]
    for i, node in enumerate(f.nodes):
        for after in node[4]:
            before[after].append(i)
    place = {}
    for i, pieces in enumerate(f.pieces):
        for k, piece in enumerate(pieces):
            if piece[0] is not None:
                place.setdefault(piece[0], (i, k))

    def kills(i, k, addr):
        at, whole = f.pieces[i][k][:2]
        return whole and at in events and _kills(events[at], addr)

    def stretch(i, k, addr):
        """The points (node, part) from which part k of node i is reached with addr unchanged."""
        points, todo = {(i, k)}, [(i, k)]
        while todo:
            i, k = todo.pop()
            while k and not kills(i, k - 1, addr):
                k -= 1
                if (i, k) in points:
                    break
                points.add((i, k))
            else:
                for j in before[i] if not k else ():
                    end = (j, len(f.pieces[j]))
                    if (f.nodes[j][0] != reg_liveness.CALL or f.nodes[j][3] == "|") and end not in points:
                        points.add(end)
                        todo.append(end)
        return points

    kept, out = {}, set()
    for at in uses:
        addr = events[at][0][0]
        if len(events[at][0]) > 1 or at not in place:
            out.add(at)
            continue
        i, k = place[at]
        points = stretch(i, k, addr)
        if (i, k + 1) in points or any(points & other for other in kept.get(addr, ())):
            out.add(at)
        else:
            kept.setdefault(addr, []).append(points)
    return out


def unfold(line):
    """A line with its memory operands as loads of their own again."""
    line = re.sub(r"\bXMN_MEM_SS(_STACK)?\(", r"XMN_LOAD_SS\1(", line)
    return re.sub(r"\bXMN_FCMP_OP(_STACK)?\(", r"XMN_FCMP_MEM\1(", line)


def rewrite_local(lines, forms):
    """The forms that need no analysis, on one function. Returns (lines, compares, operands)."""
    count = operands = 0
    if "comiss" in forms:
        lines, count = compares(lines)
    if "mem" in forms:
        new = [mem_operands(line) for line in lines]
        operands = sum(a != b for a, b in zip(lines, new))
        lines = new
    return lines, count, operands


def _in_readonly(addr, readonly):
    """Whether eight bytes at addr lie in one read-only section."""
    return any(low <= addr and addr + 8 <= high for low, high in readonly)


def rewrite_live(body, live_after, forms, readonly=()):
    """Copies through an integer and loads from read-only data, on one function body.

    live_after: Function.line_liveness() of the body. Returns (lines, copies, low loads).
    """
    out, copied, low = list(body), set(), 0
    copies = 0
    for i, line in enumerate(body):
        m = _LOAD.match(line)
        if not m:
            continue
        indent, reg, stack, addr = m.groups()
        both = reg_liveness.BIT[reg] | reg_liveness.HIGH[reg]
        named = re.compile(r"\b%s\b" % reg)
        stores = []
        for j in range(i + 1, len(body) if "copy" in forms else 0):
            code = _COMMENT.sub("", body[j])
            if _STOP.search(code):
                break
            if named.search(code):
                s = _STORE.match(body[j])
                if not s or s.group(4) != reg:
                    break
                stores.append(j)
        if stores and stores[-1] in live_after and not live_after[stores[-1]] & both:
            out[i] = "%sXMN_COPY_LOAD%s(%s, %s); /* movss */" % (indent, stack or "", reg[3], addr)
            for j in stores:
                s = _STORE.match(body[j])
                out[j] = "%sXMN_COPY_STORE%s(%s, %s); /* movss */" % (s.group(1), s.group(2) or "",
                                                                     s.group(3), reg[3])
            copied.add(reg[3])
            copies += 1
        elif ("rodata" in forms and not stack and _CONST.fullmatch(addr)
              and _in_readonly(int(addr, 0), readonly)
              and i in live_after and not live_after[i] & reg_liveness.HIGH[reg]):
            out[i] = "%s%s = XMN_LOAD_SS_RO(%s, %s); /* movss */" % (indent, reg, reg[3], addr)
            low += 1
    if copied:
        for i, line in enumerate(out):
            if "RECOMP_MEMBASE_DECL;" in line:
                out[i] = line + "".join(" XMN_COPY_DECL(%s);" % n for n in sorted(copied))
                break
        else:
            return list(body), 0, 0
    return out, copies, low


def readonly_sections(image_path):
    """[(first, end)] of the sections the image does not map writable."""
    from tools.xbe_parser.xbe_parser import XBEParser
    return [(s.virtual_addr, s.virtual_addr + s.virtual_size)
            for s in XBEParser(image_path).parse().sections if not s.flags & SECTION_WRITABLE]


def rewrite_tree(texts, forms, image=None, manual=(), pointers_pass_sse=True, readonly=(), fallback=None):
    """{file: lines} of a host_sse tree, changed in place. Returns the counts by form.

    fallback: {function: ONCE or NONE}, from sse_fold_check.py.
    """
    stats = dict.fromkeys(FORMS + ("unfolded", "jump"), 0)
    fallback = fallback or {}
    for lines in texts.values():
        i = 0
        while i < len(lines):
            if _FUNC.match(lines[i]) and i + 1 < len(lines) and lines[i + 1] == "{":
                end = i + 1
                while lines[end] != "}":
                    end += 1
                if any("RECOMP_MEMBASE_DECL;" in line for line in lines[i + 2:i + 6]):
                    lines[i + 2:end], count, operands = rewrite_local(lines[i + 2:end], forms)
                    stats["comiss"] += count
                    stats["mem"] += operands
                i = end
            i += 1
    if not forms:
        return stats
    local = stats["mem"]
    functions, where, _, _ = reg_liveness.analyse(texts, image, manual, pointers_pass_sse)
    for name, f in functions.items():
        if not f.cached:
            continue
        file, first, last = where[name]
        body = texts[file][first:last]
        if any(_OPERAND.search(line) for line in body):
            # without mem a compare reads its memory operand as a load of its own too
            for i in merged_operands(f, body, fallback.get(name) if "mem" in forms else NONE):
                body[i] = unfold(body[i])
                stats["unfolded"] += 1
        if ("copy" in forms or "rodata" in forms) and any("XMN_LOAD_SS" in line for line in body):
            body, copies, low = rewrite_live(body, f.line_liveness(), forms, readonly)
            stats["copy"] += copies
            stats["rodata"] += low
        texts[file][first:last] = body
    # what is left of each kind of memory operand
    stats["mem"] = sum(line.count("XMN_MEM_SS") for lines in texts.values() for line in lines)
    stats["jump"] = sum(line.count("XMN_FCMP_OP") for lines in texts.values() for line in lines)
    assert stats["mem"] <= local
    return stats


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("--gen", required=True, help="generated code directory, after host_sse and x87_locals")
    ap.add_argument("--out", help="directory to write (must not exist); default: in place")
    ap.add_argument("--without", default="", help="forms to leave out, comma separated: " + ", ".join(FORMS))
    ap.add_argument("--image", help="the executable: its read-only sections (rodata) and the functions "
                                    "whose address is taken (as for reg_liveness)")
    ap.add_argument("--no-sse-through-pointers", action="store_true", help="as for reg_liveness")
    ap.add_argument("--manual", nargs="*", default=[], help="as for reg_liveness")
    ap.add_argument("--mem-fallback", help="file of sse_fold_check.py: lines '<function> once|none', the "
                                           "functions whose memory operands did not all fold")
    args = ap.parse_args()
    without = {w for w in args.without.split(",") if w}
    if without - set(FORMS):
        sys.exit("unknown form: " + ", ".join(sorted(without - set(FORMS))))
    forms = set(FORMS) - without
    if not args.image:
        forms.discard("rodata")
    target = args.gen
    if args.out:
        if os.path.exists(args.out):
            sys.exit("output exists: " + args.out)
        shutil.copytree(args.gen, args.out)
        target = args.out
    texts = {}
    for name in sorted(os.listdir(target)):
        if re.fullmatch(r"recomp_\d+\.c", name):
            with open(os.path.join(target, name), encoding="utf-8", newline="") as f:
                text = f.read().replace("\r\n", "\n")
            if MARK in text or reg_liveness.MARK in text:
                sys.exit("already done, or after reg_liveness: " + name)
            texts[name] = text.split("\n")
    image = None
    if args.image:
        with open(args.image, "rb") as f:
            image = f.read()
    fallback = {}
    if args.mem_fallback:
        with open(args.mem_fallback, encoding="utf-8") as f:
            for line in f:
                name, level = line.split()
                if level not in (ONCE, NONE):
                    sys.exit("--mem-fallback: " + line.strip())
                fallback[name] = level
    stats = rewrite_tree(texts, forms, image, args.manual, not args.no_sse_through_pointers,
                         readonly_sections(args.image) if "rodata" in forms else (), fallback)
    for name, lines in texts.items():
        text = "\n".join(lines)
        if "#define RECOMP_HOST_SSE" in text:
            text = text.replace("#define RECOMP_REG_CACHE", MARK + "\n#define RECOMP_REG_CACHE", 1)
        with open(os.path.join(target, name), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    print("memory operands %d in arithmetic and %d in compares (%d more left as loads), compares %d, "
          "copies %d, low loads %d" % (stats["mem"], stats["jump"], stats["unfolded"], stats["comiss"],
                                       stats["copy"], stats["rodata"]))


if __name__ == "__main__":
    main()
