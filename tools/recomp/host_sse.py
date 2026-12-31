"""
Host SSE registers for the guest's XMM registers in a tree of the reg_cache pass.

The reg-cache pass keeps the guest registers a function names in C locals. For
the XMM registers those locals are unions of four floats, which is the right
model on every host but compiles badly on 32-bit x86: the compiler keeps such a
union in memory, moves it a lane at a time and does packed arithmetic lane by
lane (a 4x4 matrix product of some 60 guest instructions became about 1000).

This pass rewrites the cached functions of a generated tree so that the locals
are __m128 and each guest SSE instruction becomes the intrinsic for the same
instruction. Only SSE1 is used, so the result runs on a Pentium III or an
Athlon XP. The globals keep their type: the copies at the sync points convert.

Also done here, for the same hosts:
  - float compares (comiss) stay in float instead of widening to double, when
    every compare of the function is one; "less, equal or unordered" is written
    as the negated ordered compare;
  - accesses through ESP skip the address fold (RECOMP_ADDR_MASK): a guest
    stack lies in ordinary RAM, where the fold changes nothing.

The header side is templates/runtime/recomp_types.h, RECOMP_HOST_SSE. A tree is
rewritten in place or into --out; files already rewritten are left alone.

    py -3 -m tools.recomp.host_sse --gen <dir> [--out <dir>]
"""

import argparse
import os
import re
import shutil
import sys

MARK = "#define RECOMP_HOST_SSE"
_FUNC = re.compile(r"^(?:static\s+|RECOMP_NOINLINE\s+)*void\s+\w+\s*\(void\)\s*$")
_REG = r"xmm[0-7]"
_LANE0 = re.compile(r"\b(%s)\.f\[0\]" % _REG)
_FIELD = re.compile(r"\b(%s)\.([fui])\[(\d)\]" % _REG)
_ASSIGN0 = re.compile(r"\b(%s)\.f\[0\]\s*=(?!=)\s*" % _REG)
_STORE0 = re.compile(r"\bMEMF\(")
_OPS = {"+": "ADD", "-": "SUB", "*": "MUL", "/": "DIV"}
_FCMP_DECL = re.compile(r"\bdouble _fca = 0\.0, _fcb = 0\.0;")
_UNORD = r" \|\| \(_fca != _fca \|\| _fcb != _fcb\)\)"
# movlps followed by movhps into the same register. Left as they are, MSVC sees
# the low load's upper half overwritten and emits movsd xmm, which is SSE2, even
# under /arch:SSE. Halves of one 16-byte row are a single unaligned load; other
# pairs load the high half first, so that the low load has to keep it.
_ROW_LOAD = re.compile(
    r"XMN_LOAD_LOW\((%s), (.+)\); /\* movlps \*/\n\s*"
    r"XMN_LOAD_HIGH\(\1, (.+)\); /\* movhps \*/" % _REG)


def _row_load(m):
    reg, low, high = m.groups()
    base = re.fullmatch(r"(.*?)(?: \+ (0x[0-9A-Fa-f]+|\d+))?", low)
    offset = int(base.group(2) or "0", 0) + 8
    if high not in ("%s + %d" % (base.group(1), offset),
                    "%s + 0x%X" % (base.group(1), offset)):
        return ("XMN_LOAD_HIGH(%s, %s); /* movhps */\n    XMN_LOAD_LOW(%s, %s); /* movlps */"
                % (reg, high, reg, low))
    return "%s = XMN_LOADU(%s); /* movlps + movhps */" % (reg, low)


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


def _is_call(expr, name):
    """The argument text if expr is exactly name(...), else None."""
    if not expr.startswith(name + "("):
        return None
    end = _close(expr, len(name))
    return expr[len(name) + 1:end] if end == len(expr) - 1 else None


def _reads(expr):
    """Lane reads inside an expression."""
    expr = _LANE0.sub(r"XMN_GET(\1)", expr)
    return _FIELD.sub(r"XMN_LANE_\2(\1, \3)", expr)


def _scalar_operand(expr):
    """An operand of a scalar SSE instruction as an __m128, or None."""
    m = _LANE0.fullmatch(expr)
    if m:
        return m.group(1)
    addr = _is_call(expr, "MEMF")
    return None if addr is None else "XMN_LOAD_SS(%s)" % addr


def _assign0(reg, expr):
    """The statement for reg.f[0] = expr."""
    m = _LANE0.fullmatch(expr)
    if m:
        return "%s = _mm_move_ss(%s, %s)" % (reg, reg, m.group(1))
    head = reg + ".f[0] "
    if expr.startswith(head) and expr[len(head)] in _OPS:
        operand = _scalar_operand(expr[len(head) + 2:])
        if operand:
            return "%s = XMN_%s_SS(%s, %s)" % (reg, _OPS[expr[len(head)]], reg, operand)
    arg = _is_call(expr, "sqrtf")
    if arg is not None:
        operand = _scalar_operand(arg)
        if operand:
            return "%s = _mm_move_ss(%s, _mm_sqrt_ss(%s))" % (reg, reg, operand)
    if expr.startswith("(float)(int32_t)"):
        value = expr[len("(float)(int32_t)"):]
        if re.fullmatch(r"\w+", value) or _is_call(value, "MEM32") is not None:
            return "%s = _mm_cvtsi32_ss(%s, (int)%s)" % (reg, reg, value)
    return "%s = _mm_move_ss(%s, _mm_set_ss((float)(%s)))" % (reg, reg, _reads(expr))


def rewrite_line(line):
    """One line of a cached function."""
    if "RecompXmm r_xmm" in line:
        return re.sub(r"RecompXmm (r_xmm\d) = (g_xmm\d);", r"__m128 \1 = XMN_FROM_GLOBAL(\2);", line)
    if line.startswith("#define RECOMP_REGS_"):
        line = re.sub(r"\b(r_xmm\d) = (g_xmm\d)", r"\1 = XMN_FROM_GLOBAL(\2)", line)
        return re.sub(r"\b(g_xmm\d) = (r_xmm\d)", r"XMN_TO_GLOBAL(\1, \2)", line)
    if "xmm" not in line or line.startswith("#"):
        return line
    unaligned = "/* movups */" in line
    # comment text may hold anything: keep it out of the rewrites
    body, comment = line, ""
    k = line.find("/*")
    if k >= 0 and line.find(";", line.find("*/", k)) < 0:
        body, comment = line[:k], line[k:]
    # xmmN.f[0] = expr;
    out = ""
    while True:
        m = _ASSIGN0.search(body)
        if not m:
            break
        end = body.index(";", m.end())
        out += body[:m.start()] + _assign0(m.group(1), body[m.end():end])
        body = body[end:]
        # the parts already rewritten must not be searched again
        out, body = out + body[0], body[1:]
    body = out + body
    # MEMF(addr) = xmmN.f[0];
    pos = 0
    while True:
        m = _STORE0.search(body, pos)
        if not m:
            break
        end = _close(body, m.end() - 1)
        s = re.match(r"\s*=\s*(%s)\.f\[0\];" % _REG, body[end + 1:])
        pos = m.end()
        if s:
            new = "XMN_STORE_SS(%s, %s);" % (body[m.end():end], s.group(1))
            body = body[:m.start()] + new + body[end + 1 + s.end():]
            pos = m.start() + len(new)
    # whole-register helpers
    while True:
        k = body.find("XMM_SCALAR(MEMF(")
        if k < 0:
            break
        start = k + len("XMM_SCALAR")
        end = _close(body, start)
        addr = _is_call(body[start + 1:end], "MEMF")
        if addr is None:
            raise ValueError("XMM_SCALAR: " + line)
        body = body[:k] + "XMN_LOAD_SS(%s)" % addr + body[end + 1:]
    body = re.sub(r"\(uint32_t\)recomp_cvt_si32\(\(double\)(%s)\.f\[0\], g_mxcsr, 1\)" % _REG,
                  r"(uint32_t)_mm_cvttss_si32(\1)", body)
    body = re.sub(r"\bXMM_MEM\(", "XMN_LOADU(" if unaligned else "XMN_LOAD(", body)
    body = re.sub(r"\bXMM_STORE\(", "XMN_STOREU(" if unaligned else "XMN_STORE(", body)
    body = re.sub(r"\bXMM_(?=[A-Z])", "XMN_", body)
    return _reads(body) + comment


def rewrite_function(lines):
    """A whole function, body and the #define lines before it included."""
    text = "\n".join(lines)
    if "RECOMP_MEMBASE_DECL;" not in text:
        return lines, False
    if _FCMP_DECL.search(text):
        sets = len(re.findall(r"\b_fca = ", text)) - 1
        sse = 0
        for line in lines:
            m = re.search(r"\b_fca = %s\.f\[0\]; _fcb = (.*?);" % _REG, line)
            if m and _scalar_operand(m.group(1)):
                sse += 1
        if sets == sse:
            text = _FCMP_DECL.sub("float _fca = 0.0f, _fcb = 0.0f;", text)
    text = re.sub(r"\(_fca <= _fcb" + _UNORD, "!(_fca > _fcb)", text)
    text = re.sub(r"\(_fca < _fcb" + _UNORD, "!(_fca >= _fcb)", text)
    text = "\n".join(rewrite_line(line) for line in text.split("\n"))
    text = _ROW_LOAD.sub(_row_load, text)
    text = re.sub(r"\b(S?MEM(?:8|16|32|64|F|D)|XMN_(?:LOAD|STORE)(?:U|_SS)?)\(esp(?=[ ),])",
                  r"\1_STACK(esp", text)
    return text.split("\n"), True


def rewrite_chunk(text):
    """A generated file. Returns (text, functions rewritten)."""
    if MARK in text or "#define RECOMP_REG_CACHE" not in text:
        return text, 0
    out, count = [], 0
    lines = text.replace("\r\n", "\n").split("\n")
    i = 0
    cached = True       # the pass left a function on the globals: names mapped back
    while i < len(lines):
        if lines[i].startswith("#define esp "):
            cached = lines[i] != "#define esp g_esp"
        # a cached function: its RECOMP_REGS_ macros, the header line, the body
        j = i
        while j < len(lines) and lines[j].startswith("#define RECOMP_REGS_"):
            j += 1
        if j < len(lines) and _FUNC.match(lines[j]) and lines[j + 1] == "{":
            end = j + 1
            while lines[end] != "}":
                end += 1
            new, done = lines[i:end + 1], False
            if cached:
                new, done = rewrite_function(new)
            out += new
            count += done
            i = end + 1
        else:
            out.append(lines[i])
            i += 1
    text = "\n".join(out)
    return text.replace("#define RECOMP_REG_CACHE", MARK + "\n#define RECOMP_REG_CACHE", 1), count


def main():
    ap = argparse.ArgumentParser(description=__doc__.strip().splitlines()[0])
    ap.add_argument("--gen", required=True, help="generated code directory, after reg_cache")
    ap.add_argument("--out", help="directory to write (must not exist); default: in place")
    args = ap.parse_args()
    target = args.gen
    if args.out:
        if os.path.exists(args.out):
            sys.exit("output exists: " + args.out)
        shutil.copytree(args.gen, args.out)
        target = args.out
    total = files = 0
    for name in sorted(os.listdir(target)):
        if not re.fullmatch(r"recomp_\d+\.c", name):
            continue
        path = os.path.join(target, name)
        with open(path, encoding="utf-8", newline="") as f:
            text = f.read()
        new, count = rewrite_chunk(text)
        if count:
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write(new)
            files += 1
            total += count
    print("%d functions in %d files" % (total, files))


if __name__ == "__main__":
    main()
