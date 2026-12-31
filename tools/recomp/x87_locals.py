"""
Host locals for the guest's x87 stack in a tree of the reg_cache pass.

The recompiler models the x87 register stack as eight doubles in thread-local
memory with a moving top. That is right across calls and joins, but inside a
run of code it costs an index computation and a memory round trip for every
fld, fmul and fstp, and the compiler cannot remove them: the store of a float to
guest memory may alias the stack.

This pass follows the stack through each straight run of code and gives every
value a C local. The thread-local stack is brought up to date before a call, a
return, a jump (inside the branch, so the run goes on past a conditional one)
and a label something jumps to; after those it is read again when needed. A
statement the pass does not know is left as it is, with the stack up to date.

Calls of small leaf functions can be replaced by C: --leaf names a header that
is copied into the tree and included by the rewritten files. A line

    /* RECOMP_LEAF 00012340 (stack:float stack:float st0) -> fp */

declares the inline function recomp_leaf_00012340 for the guest function at that
address. The arguments are, in order, "stack:float", "stack:double" or
"stack:u32" for the cdecl arguments on the guest stack, then st0 for a value
popped off the x87 stack; "esp" passes the stack pointer at the call (where the
arguments start), for a function that leaves an address in its own frame in a
register. The result is "fp" (pushed on the x87 stack), "edx:eax"
(a 64-bit integer), "eax" or "none". More words may follow the result:

    ret 8               the function pops 8 bytes of arguments (stdcall)
    sets ecx edx xmm1   other registers it leaves changed: the inline function
                        takes a pointer to each, in this order, before the
                        arguments (uint32_t * for the general registers,
                        __m128 * for the SSE ones, which need host_sse)
    dead ecx            registers it changes that no caller reads afterwards
                        (not used here: for the declaration's tests and checks)
    reads ecx           registers in "sets" whose value at the call it reads
                        too, as a pointer (a thiscall's this; not used here:
                        for the declaration's tests)

A register the function changes and a caller may read must be a result or in
"sets": the inline function replaces the call for every caller.

    py -3 -m tools.recomp.x87_locals --gen <dir> [--out <dir>] [--leaf <header>]
"""

import argparse
import os
import re
import shutil
import sys

MARK = "#define RECOMP_X87_LOCALS"
_FUNC = re.compile(r"^(?:static\s+|RECOMP_NOINLINE\s+)*void\s+\w+\s*\(void\)\s*$")
_REG = r"(?:fp_top\(\)|fp_st1\(\)|g_fp_stack\[\(g_fp_top \+ \d\) & 7\])"
_REG_RE = re.compile(_REG)
_TOUCH = re.compile(r"\bfp_(?:push|pop|top|st|st1)\b|\bg_fp_(?:top|stack)\b")
_LABEL = re.compile(r"^(loc_\w+)\s*:")
_CALL = re.compile(r"\bRECOMP_\w*CALL\w*\(|\bsub_[0-9A-F]{8}(?:_gen)?\(\)|\bRECOMP_(?:UNIMPL|REGS_STORE|REGS_LOAD)\b"
    # helpers that use the whole stack state
    r"|\brecomp_(?:fninit|fnsave|frstor|fxsave|fxrstor|fldenv|fnstenv|fp_(?:env|status|tag)_\w+|setjmp\w*|guest_longjmp)\b")
_COND = re.compile(r"^(\s*if \(.*\)) (goto \w+;)(.*)$")
_COND_BACK = re.compile(r"^(\s*if \(.*\)) \{ (RECOMP_BACK_EDGE\(\w+\); goto \w+;) \}(.*)$")
_LEAF_DECL = re.compile(r"RECOMP_LEAF ([0-9A-F]{8}) \(([^)]*)\) -> ([^*\n]*)")
_LEAF_CALL = re.compile(
    r"^(\s*)PUSH32\(esp, 0x[0-9A-F]{8}u\); \{ RECOMP_REGS_STORE\(\); "
    r"RECOMP_ABI_CALL\(0x([0-9A-F]{8})u, sub_\w+\); RECOMP_REGS_LOAD\(\); \}(.*)$")
_STATUS_TOP = "((g_fp_top & 7u)"


def _depth(reg):
    if reg == "fp_top()":
        return 0
    if reg == "fp_st1()":
        return 1
    return int(re.search(r"\+ (\d)", reg).group(1))


def _split(body):
    """Statements of a line of code; None when braces or text do not fit."""
    out, depth, start = [], 0, 0
    for i, ch in enumerate(body):
        if ch in "({":
            depth += 1
        elif ch in ")}":
            depth -= 1
            if ch == "}" and depth == 0:
                out.append(body[start:i + 1].strip())
                start = i + 1
        elif ch == ";" and depth == 0:
            out.append(body[start:i + 1].strip())
            start = i + 1
    if depth or body[start:].strip():
        return None
    return [s for s in out if s]


class _Stack:
    """The x87 stack of a run: locals above what is still in g_fp_stack."""

    def __init__(self):
        self.max = 0
        self.reset()

    def reset(self):
        self.popped = 0      # entries of g_fp_stack taken over or dropped
        self.regs = []       # locals, bottom first; (name, home slot or None)

    def fresh(self):
        used = {n for n, _ in self.regs}
        k = 0
        while "_st%d" % k in used:
            k += 1
        self.max = max(self.max, k + 1)
        return "_st%d" % k

    def load(self, depth, out):
        """Make the entry at depth a local."""
        while len(self.regs) <= depth:
            name = self.fresh()
            out.append("%s = g_fp_stack[(g_fp_top + %du) & 7u];" % (name, self.popped))
            self.regs.insert(0, (name, self.popped))
            self.popped += 1

    def name(self, depth):
        return self.regs[-1 - depth][0]

    def push(self, expr, out):
        name = self.fresh()
        out.append("%s = %s;" % (name, expr))
        self.regs.append((name, None))

    def pop(self):
        if self.regs:
            self.regs.pop()
        else:
            self.popped += 1

    def flush(self):
        """Statements that bring g_fp_stack up to date. The state is kept."""
        out = []
        n = len(self.regs)
        for i, (name, home) in enumerate(self.regs):
            slot = self.popped - 1 - i
            if home != slot:
                out.append("g_fp_stack[(g_fp_top + %du) & 7u] = %s;" % (slot & 7, name))
        move = (self.popped - n) & 7
        if move:
            out.append("g_fp_top = (g_fp_top + %du) & 7u;" % move)
        return " ".join(out)


def _statement(s, st, out):
    """Translate one statement onto the locals. False: not known."""
    if s == "fp_pop();":
        st.pop()
        return True
    m = re.fullmatch(r"\{ (%s = [^;]*;) fp_pop\(\); \}" % _REG, s)
    if m:
        return _statement(m.group(1), st, out) and _statement("fp_pop();", st, out)
    m = re.fullmatch(r"\{ double _t = (%s); (%s) = (%s); (%s) = _t; \}" % ((_REG,) * 4), s)
    if m:
        a, b = _depth(m.group(1)), _depth(m.group(3))
        if _depth(m.group(2)) != a or _depth(m.group(4)) != b:
            return False
        st.load(max(a, b), out)
        r = st.regs
        r[-1 - a], r[-1 - b] = r[-1 - b], r[-1 - a]
        return True
    m = re.fullmatch(r"\{ double _t = (%s); fp_push\(_t\); \}" % _REG, s)
    if m:
        d = _depth(m.group(1))
        st.load(d, out)
        st.push(st.name(d), out)
        return True
    m = re.fullmatch(r"if \(recomp_fp_trig_in_range\(fp_top\(\)\)\) fp_top\(\) = (\w+)\(fp_top\(\)\);", s)
    if m:
        s = "fp_top() = recomp_fp_trig_in_range(fp_top()) ? %s(fp_top()) : fp_top();" % m.group(1)
    m = re.fullmatch(r"fp_push\((.*)\);", s)
    if m:
        expr = _expr(m.group(1), st, out)
        if expr is None:
            return False
        st.push(expr, out)
        return True
    m = re.match(r"(%s) = (.*);$" % _REG, s)
    if m and ";" not in m.group(2):
        d = _depth(m.group(1))
        # the whole old value is read before the new one is named
        refs = [_depth(r) for r in _REG_RE.findall(m.group(2))]
        st.load(max(refs + [d]), out)
        expr = _expr(m.group(2), st, out)
        if expr is None:
            return False
        name = st.name(d)
        if sum(n == name for n, _ in st.regs) > 1:
            name = st.fresh()
        out.append("%s = %s;" % (name, expr))
        st.regs[-1 - d] = (name, None)
        return True
    if re.search(r"fp_push|fp_pop|%s = (?!=)" % _REG, s):
        return False
    expr = _expr(s, st, out)
    if expr is None:
        return False
    out.append(expr)
    return True


def _expr(text, st, out):
    """text with its stack reads on locals; None if something is left over."""
    refs = [_depth(r) for r in _REG_RE.findall(text)]
    if refs:
        st.load(max(refs), out)
    text = _REG_RE.sub(lambda m: st.name(_depth(m.group(0))), text)
    move = (st.popped - len(st.regs)) & 7
    if move:
        text = text.replace(_STATUS_TOP, "(((g_fp_top + %du) & 7u)" % move)
    if _TOUCH.search(text.replace("(g_fp_top + %du)" % move, "").replace(_STATUS_TOP, "")):
        return None
    return text


def _leaf_args(leaf, st, out, suffix):
    args, offset = [], 0
    for kind in leaf[0]:
        if kind == "esp":
            args.append("esp")
            continue
        if kind == "st0":
            st.load(0, out)
            args.append(st.name(0))
            st.pop()
            continue
        macro = {"stack:float": "MEMF", "stack:double": "MEMD", "stack:u32": "MEM32"}[kind]
        args.append("%s%s(esp%s)" % (macro, suffix, " + %d" % offset if offset else ""))
        offset += 8 if kind == "stack:double" else 4
    return ", ".join(args)


def _names_reg(reg, text):
    """Whether a function keeps reg in a local (else it lives in the global)."""
    return re.search(r"\br_%s = " % reg, text) is not None


def _result_reg(reg, text):
    """Where a leaf's result goes. A function that does not name the register
    may still return it to its caller, so then it is the global."""
    return reg if _names_reg(reg, text) else "g_" + reg


def _leaf_sets(regs, text):
    """Pointer arguments for the registers a leaf sets: (refs, before, after).
    A register the function does not keep in a local is the global; an SSE one
    goes through a local copy of it."""
    refs, before, after = [], [], []
    for reg in regs:
        if _names_reg(reg, text):
            refs.append("&" + reg)
        elif reg.startswith("xmm"):
            before.append("__m128 _%s = XMN_FROM_GLOBAL(g_%s);" % (reg, reg))
            after.append("XMN_TO_GLOBAL(g_%s, _%s);" % (reg, reg))
            refs.append("&_" + reg)
        else:
            refs.append("&g_" + reg)
    return refs, before, after


def rewrite_function(lines, leaves=None, suffix=""):
    """A cached function, with its #define lines. Returns (lines, changed)."""
    leaves = leaves or {}
    text = "\n".join(lines)
    if not _TOUCH.search(text) and not any(a in text for a in leaves):
        return lines, False
    targets = set(re.findall(r"goto (loc_\w+);", text))
    st, out, changed = _Stack(), [], False
    body_at = None
    for line in lines:
        if body_at is None:
            out.append(line)
            if line == "{":
                body_at = len(out)
            continue
        if line.lstrip().startswith("#") or line.endswith("\\") or "_fp_value" in line:
            out.append(line)
            continue
        indent = re.match(r"\s*", line).group(0)
        m = _LEAF_CALL.match(line)
        if m and m.group(2) in leaves and (suffix or not any(
                r.startswith("xmm") for r in leaves[m.group(2)][3])):
            leaf, loads = leaves[m.group(2)], []
            refs, before, after = _leaf_sets(leaf[3], text)
            args = ", ".join(refs + [a for a in [_leaf_args(leaf, st, loads, suffix)] if a])
            call = "recomp_leaf_%s(%s)" % (m.group(2), args)
            code = before + loads
            if leaf[1] == "fp":
                st.push(call, code)
            elif leaf[1] == "eax":
                code.append("%s = %s;" % (_result_reg("eax", text), call))
            elif leaf[1] == "none":
                code.append(call + ";")
            else:
                code.append("{ uint64_t _v = (uint64_t)%s; %s = (uint32_t)_v; "
                            "%s = (uint32_t)(_v >> 32); }" % (
                                call, _result_reg("eax", text), _result_reg("edx", text)))
            code += after
            if leaf[2]:
                code.append("esp += %d;" % leaf[2])
            if before:
                code = ["{"] + code + ["}"]
            out.append(m.group(1) + " ".join(code) + m.group(3))
            changed = True
            continue
        m = _LABEL.match(line)
        if m:
            if m.group(1) in targets:
                pending = st.flush()
                if pending:
                    out.append("    " + pending)
                st.reset()
            out.append(line)
            continue
        m = _COND.match(line)
        if m and not _TOUCH.search(line):
            pending = st.flush()
            out.append("%s { %s %s }%s" % (m.group(1), pending, m.group(2), m.group(3))
                       if pending else line)
            continue
        m = _COND_BACK.match(line)
        if m and not _TOUCH.search(line):
            pending = st.flush()
            out.append("%s { %s %s }%s" % (m.group(1), pending, m.group(2), m.group(3))
                       if pending else line)
            continue
        # comment text may hold anything: keep it out of the rewrites
        body, comment = line, ""
        k = line.find("/*")
        if k >= 0 and line.find(";", line.find("*/", k)) < 0:
            body, comment = line[:k], line[k:]
        if re.match(r"\s*g_fp_control_word = ", body):
            out.append(body.rstrip() + " RECOMP_X87_CONTROL(); " + comment)
            changed = True
            continue
        if _TOUCH.search(body):
            parts = _split(body)
            if parts is not None and not re.search(r"\b(goto|return)\b", body) \
                    and not _CALL.search(body):
                saved = (st.popped, list(st.regs))
                code = []
                if all([_statement(s, st, code) for s in parts]):
                    if code:
                        out.append(indent + " ".join(code) + (" " + comment if comment else ""))
                    elif comment:
                        out.append(indent + comment)
                    changed = True
                    continue
                st.popped, st.regs = saved
            pending = st.flush()
            if pending:
                out.append(indent + pending)
            st.reset()
            out.append(line)
            continue
        # a switch leaves at its first line: nothing between it and the cases runs
        if re.search(r"\b(goto|return|switch)\b", body) or _CALL.search(body):
            pending = st.flush()
            if pending:
                out.append(indent + pending)
            st.reset()
        elif line == "}":
            pending = st.flush()
            if pending:
                out.append("    " + pending)
            st.reset()
        out.append(line)
    if changed and st.max:
        out.insert(body_at, "    double %s;" % ", ".join("_st%d" % k for k in range(st.max)))
    return out, changed


def read_leaves(text):
    """The RECOMP_LEAF declarations of a header:
    address -> (arguments, result, bytes popped, registers set)."""
    leaves = {}
    for m in _LEAF_DECL.finditer(text):
        words = m.group(3).split()
        result, popped, sets, part = words[0], 0, [], None
        for w in words[1:]:
            if w in ("ret", "sets", "dead", "reads"):
                part = w
            elif part == "ret":
                popped = int(w, 0)
            elif part == "sets":
                sets.append(w)
        leaves[m.group(1)] = (m.group(2).split(), result, popped, sets)
    return leaves


def rewrite_chunk(text, leaves=None, header=None):
    """A generated file. Returns (text, functions rewritten)."""
    if MARK in text or "#define RECOMP_REG_CACHE" not in text:
        return text, 0
    out, count, i = [], 0, 0
    lines = text.replace("\r\n", "\n").split("\n")
    suffix = "_STACK" if "#define RECOMP_HOST_SSE" in text else ""
    cached = True       # False for a function left on the globals
    while i < len(lines):
        if lines[i].startswith("#define esp "):
            cached = lines[i] != "#define esp g_esp"
        if _FUNC.match(lines[i]) and lines[i + 1] == "{":
            end = i + 1
            while lines[end] != "}":
                end += 1
            # a function on the globals shares them with the code it inlines
            new, done = rewrite_function(lines[i:end + 1], leaves if cached else None, suffix)
            out += new
            count += done
            i = end + 1
        else:
            out.append(lines[i])
            i += 1
    text = "\n".join(out)
    if header:
        # after the last #include of the file's head
        k = text.rindex("#include", 0, text.index("\nvoid "))
        k = text.index("\n", k)
        text = text[:k] + '\n#include "%s"' % header + text[k:]
    return text.replace("#define RECOMP_REG_CACHE", MARK + "\n#define RECOMP_REG_CACHE", 1), count


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("--gen", required=True, help="generated code directory, after reg_cache")
    ap.add_argument("--out", help="directory to write (must not exist); default: in place")
    ap.add_argument("--leaf", help="header with inline replacements of leaf functions")
    args = ap.parse_args()
    target, leaves, header = args.gen, None, None
    if args.leaf:
        with open(args.leaf, encoding="utf-8") as f:
            leaves = read_leaves(f.read())
        header = os.path.basename(args.leaf)
    if args.out:
        if os.path.exists(args.out):
            sys.exit("output exists: " + args.out)
        shutil.copytree(args.gen, args.out)
        target = args.out
    if args.leaf:
        shutil.copyfile(args.leaf, os.path.join(target, header))
    total = files = 0
    for name in sorted(os.listdir(target)):
        if not re.fullmatch(r"recomp_\d+\.c", name):
            continue
        path = os.path.join(target, name)
        with open(path, encoding="utf-8", newline="") as f:
            text = f.read()
        new, count = rewrite_chunk(text, leaves, header)
        if count:
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write(new)
            files += 1
            total += count
    print("%d functions in %d files" % (total, files))


if __name__ == "__main__":
    main()
