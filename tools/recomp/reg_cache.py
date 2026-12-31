"""
Register caching for translated functions (pass reg_cache of tools.recomp.optimize).

Generated code names the guest registers eax..edi and esp, which the runtime
header maps to thread-local globals (g_eax ...). That keeps every register in
memory: each read and each write is a TLS access, and because guest memory is
volatile the compiler reloads the TLS block and the memory offset around every
guest load and store. A short run of x86 becomes three to four times as many
host instructions, and the registers' values travel through store forwarding
instead of host registers.

This pass gives each function its own copy of the registers it names. The
copies are loaded from the globals at entry, written back before anything that
can look at the globals (a call of any kind, a tail call, a return), and
reloaded after a call returns. Between those points they are plain C locals the
compiler can keep in host registers.

What may read or write the globals is decided conservatively: every call is a
sync point unless the callee is on PURE_CALLS, a helper known to touch no guest
general-purpose register. A function the pass cannot rewrite safely keeps the
globals (it is wrapped in #undef/#define lines that map the names back):
  - it uses setjmp (a C local changed after setjmp is indeterminate after the
    longjmp, and the lifter's setjmp idiom reads registers back from globals);
  - a sync call appears where a statement cannot be wrapped (inside an
    expression or a condition).

The header side lives in templates/runtime/recomp_types.h under
RECOMP_REG_CACHE: the register names map to the locals r_eax .... The pass
declares the locals a function uses and defines RECOMP_REGS_STORE and
RECOMP_REGS_LOAD around it for exactly that set. A chunk is compiled in this mode
only when it defines RECOMP_REG_CACHE before including the header, so hand
written code and other generated files keep the globals.
"""

import argparse
import os
import re
import sys

REGS = ("eax", "ecx", "edx", "ebx", "esi", "edi", "esp")
# SSE and MMX registers, cached the same way (RecompXmm / RecompMmx locals).
VREGS = tuple("xmm%d" % i for i in range(8)) + tuple("mm%d" % i for i in range(8))
VTYPE = {r: ("RecompXmm" if r.startswith("xmm") else "RecompMmx") for r in VREGS}

# Helpers and macros that read and write only their arguments, guest memory,
# or state other than the guest general-purpose registers (FPU, SSE, MMX,
# flags, DF). Anything else called from a translated function is a sync point.
PURE_PREFIXES = (
    "MEM", "SMEM", "XMM_", "MMX_", "CMP_", "TEST_", "fp_", "LO", "HI",
    "SET_", "ZX", "SX", "ROL", "ROR", "RECOMP_ATOMIC_", "recomp_x87_",
    "recomp_f80_", "RECOMP_FCMP", "RECOMP_ICALL_GUARD_", "PUSH", "POP",
)
PURE_CALLS = frozenset((
    "XBOX_PTR", "RECOMP_FP_PC", "RECOMP_PARITY8", "RECOMP_DF_STEP",
    "BSWAP32", "RC_ROT", "memcpy", "memset", "memmove", "memcmp",
    "fabs", "fabsf", "sqrt", "sqrtf", "atan2", "atan2f", "log2", "expm1",
    "isfinite", "isnan", "floor", "ceil", "fmod", "sin", "cos", "tan",
    "recomp_cvt_si32", "recomp_fist", "recomp_fp_trig_in_range",
    "recomp_fscale", "recomp_frndint", "recomp_fxam", "recomp_fprem",
    "recomp_atan2", "recomp_log2", "recomp_expm1", "recomp_fxtract",
    "recomp_fp_round24", "recomp_pushfd", "recomp_popfd", "lahf",
    "recomp_udiv32", "recomp_sdiv32",
    "xbox_ReadTimeStampCounter", "xbox_Cpuid", "xbox_PortIn", "xbox_PortOut",
    "recomp_debug_service",
))
C_KEYWORDS = frozenset((
    "if", "for", "while", "switch", "return", "sizeof", "do", "else",
    "case", "goto", "break", "continue", "default",
))

_FUNC_START = re.compile(r"^(?:static\s+)?void\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(void\)\s*$")
_IDENT_CALL = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(")
_RETURN = re.compile(r"\breturn\s*;")
_COMMENT = re.compile(r"/\*.*?\*/", re.S)


class Bail(Exception):
    """The function cannot be rewritten; it keeps the globals."""


def _is_pure(name):
    return name in PURE_CALLS or name.startswith(PURE_PREFIXES)


def _blank_comments(text):
    """Comments replaced by spaces of the same length, so offsets agree."""
    return _COMMENT.sub(lambda m: re.sub(r"[^\n]", " ", m.group(0)), text)


def _blank_preprocessor(text):
    """Preprocessor lines (with continuations) replaced by spaces."""
    out = []
    cont = False
    for line in text.split("\n"):
        if cont or line.lstrip().startswith("#"):
            cont = line.rstrip().endswith("\\")
            out.append(" " * len(line))
        else:
            out.append(line)
    return "\n".join(out)


def _match_paren(code, open_at):
    depth = 0
    for i in range(open_at, len(code)):
        c = code[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i
    raise Bail("unbalanced parentheses")


def _match_paren_back(code, close_at):
    depth = 0
    for i in range(close_at, -1, -1):
        c = code[i]
        if c == ")":
            depth += 1
        elif c == "(":
            depth -= 1
            if depth == 0:
                return i
    raise Bail("unbalanced parentheses")


def _statement_position(code, at):
    """True when a statement may start at offset `at`."""
    i = at - 1
    while i >= 0 and code[i] in " \t\r\n":
        i -= 1
    if i < 0 or code[i] in ";{}:":
        # ':' is a label (`loc_X: ;` is followed by a statement) or a case;
        # the ternary operator is never emitted around a call.
        return True
    if code[i] == ")":
        o = _match_paren_back(code, i)
        j = o - 1
        while j >= 0 and code[j] in " \t":
            j -= 1
        k = j
        while k >= 0 and (code[k].isalnum() or code[k] == "_"):
            k -= 1
        return code[k + 1:j + 1] in ("if", "while", "for")
    if code[max(0, i - 3):i + 1] == "else" and (i < 4 or not (code[i - 4].isalnum() or code[i - 4] == "_")):
        return True
    return False


def _used_regs(code):
    return [r for r in REGS + VREGS if re.search(r"\b%s\b" % r, code)]


def rewrite_function(text):
    """Rewrite one translated function. Returns the new text; raises Bail."""
    lines = text.split("\n")
    head = None
    for idx, line in enumerate(lines):
        if _FUNC_START.match(line):
            head = idx
            break
    if head is None or head + 1 >= len(lines) or lines[head + 1].strip() != "{":
        raise Bail("no function header")
    close = len(lines) - 1
    while close > head and lines[close].strip() == "":
        close -= 1
    if lines[close].strip() != "}":
        raise Bail("no closing brace")

    body_start = sum(len(l) + 1 for l in lines[:head + 2])
    body_end = sum(len(l) + 1 for l in lines[:close])
    body = text[body_start:body_end]
    # The lifter reads the stack pointer straight from the global before an
    # indirect call; with the registers cached the local is the live one.
    body = re.sub(r"\bg_esp\b", "esp", body)

    scan = _blank_preprocessor(_blank_comments(body))
    if re.search(r"\b(setjmp|_setjmp|longjmp)\b", scan):
        raise Bail("setjmp")
    regs = _used_regs(scan)
    if not regs:
        return None  # nothing to cache; the function compiles either way

    # Collect the edits: (start, end, replacement) on body offsets.
    edits = []
    pos = 0
    returns = [r for r in _RETURN.finditer(scan)]
    ri = 0
    m = _IDENT_CALL.search(scan, pos)
    while True:
        if m and m.start() < pos:
            m = _IDENT_CALL.search(scan, pos)
        while ri < len(returns) and returns[ri].start() < pos:
            ri += 1
        r = returns[ri] if ri < len(returns) else None
        if not m and not r:
            break
        if r and (not m or r.start() < m.start()):
            if not _statement_position(scan, r.start()):
                raise Bail("return in expression")
            edits.append((r.start(), r.end(), "{ RECOMP_REGS_STORE(); return; }"))
            pos = r.end()
            continue
        name = m.group(1)
        if name in C_KEYWORDS or name in REGS or name in VREGS or _is_pure(name):
            pos = m.end()
            continue
        open_at = m.end() - 1
        close_at = _match_paren(scan, open_at)
        k = close_at + 1
        while k < len(scan) and scan[k] in " \t":
            k += 1
        if k >= len(scan) or scan[k] != ";" or not _statement_position(scan, m.start()):
            raise Bail(f"call of {name} inside an expression")
        call = body[m.start():k + 1]
        tail = re.compile(r"\s*return\s*;").match(scan, k + 1)
        if tail:
            edits.append((m.start(), tail.end(),
                          "{ RECOMP_REGS_STORE(); %s return; }" % call))
            pos = tail.end()
        else:
            edits.append((m.start(), k + 1,
                          "{ RECOMP_REGS_STORE(); %s RECOMP_REGS_LOAD(); }" % call))
            pos = k + 1

    out = []
    last = 0
    for s, e, rep in edits:
        out.append(body[last:s])
        out.append(rep)
        last = e
    out.append(body[last:])
    new_body = "".join(out)

    # Only the registers this function names are copied, so a call costs a
    # store and a load per register the function actually uses.
    store = ", ".join("g_%s = r_%s" % (r, r) for r in regs)
    load = ", ".join("r_%s = g_%s" % (r, r) for r in regs)
    defs = ["#define RECOMP_REGS_STORE() ((void)(%s))" % store,
            "#define RECOMP_REGS_LOAD() ((void)(%s))" % load]
    undefs = ["#undef RECOMP_REGS_STORE", "#undef RECOMP_REGS_LOAD"]
    gprs = [r for r in regs if r in REGS]
    decls = []
    if gprs:
        decls.append("    uint32_t %s;" % ", ".join("r_%s = g_%s" % (r, r) for r in gprs))
    for r in regs:
        if r in VTYPE:
            decls.append("    %s r_%s = g_%s;" % (VTYPE[r], r, r))
    decl = "\n".join(decls)
    fall_off = "    RECOMP_REGS_STORE();"
    return "\n".join(lines[:head] + defs + lines[head:head + 2]) + "\n" \
        + decl + "\n" + new_body + fall_off + "\n" \
        + "\n".join(lines[close:] + undefs)


_GLOBAL_NAMES = "\n".join("#undef %s\n#define %s g_%s" % (r, r, r) for r in REGS + VREGS)
_LOCAL_NAMES = "\n".join("#undef %s\n#define %s r_%s" % (r, r, r) for r in REGS + VREGS)


def with_membase(text):
    """The function with RECOMP_MEMBASE_DECL as its first statement: in a
    RECOMP_REG_CACHE chunk XBOX_PTR names that local (recomp_types.h)."""
    lines = text.split("\n")
    for idx, line in enumerate(lines):
        if _FUNC_START.match(line) and idx + 1 < len(lines) and lines[idx + 1].strip() == "{":
            lines.insert(idx + 2, "    RECOMP_MEMBASE_DECL;")
            return "\n".join(lines)
    return text  # not a function split_functions recognises; left as it is


def cache_function(text, stats=None):
    """The function text for a RECOMP_REG_CACHE chunk."""
    try:
        new = rewrite_function(text)
    except Bail as e:
        if stats is not None:
            stats["kept_globals"] = stats.get("kept_globals", 0) + 1
            stats.setdefault("reasons", {}).setdefault(str(e), 0)
            stats["reasons"][str(e)] += 1
        return ("/* register cache off: kept the globals */\n"
                + _GLOBAL_NAMES + "\n" + with_membase(text) + "\n" + _LOCAL_NAMES)
    if stats is not None:
        stats["cached"] = stats.get("cached", 0) + 1
    return with_membase(text if new is None else new)


def split_functions(chunk):
    """(prefix, [function texts], suffix) of a generated chunk file."""
    lines = chunk.split("\n")
    starts = [i for i, l in enumerate(lines) if _FUNC_START.match(l)
              and i + 1 < len(lines) and lines[i + 1].strip() == "{"]
    if not starts:
        return chunk, [], ""
    funcs = []
    prefix = "\n".join(lines[:starts[0]])
    for n, s in enumerate(starts):
        e = starts[n + 1] if n + 1 < len(starts) else len(lines)
        # A function ends at its first column-0 closing brace.
        end = s + 1
        while end < e and lines[end] != "}":
            end += 1
        funcs.append(("\n".join(lines[s:end + 1]), "\n".join(lines[end + 1:e])))
    return prefix, funcs, ""


def cache_chunk(chunk, stats=None):
    """A whole generated chunk rewritten for RECOMP_REG_CACHE."""
    if "#define RECOMP_REG_CACHE" in chunk:
        return chunk
    prefix, funcs, _ = split_functions(chunk)
    if not funcs:
        return chunk
    prefix = prefix.replace("#define RECOMP_GENERATED_CODE",
                            "#define RECOMP_GENERATED_CODE\n#define RECOMP_REG_CACHE", 1)
    parts = [prefix]
    for body, between in funcs:
        parts.append(cache_function(body, stats))
        parts.append(between)
    return "\n".join(parts)


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Rewrite generated recomp chunks to cache guest registers "
                    "in locals, as tools.recomp.optimize does.")
    ap.add_argument("files", nargs="+", help="generated chunk files (recomp_NNNN.c)")
    ap.add_argument("-o", "--out-dir", required=True, help="where to write the rewritten files")
    args = ap.parse_args(argv)
    os.makedirs(args.out_dir, exist_ok=True)
    stats = {}
    for path in args.files:
        with open(path, "r", encoding="utf-8") as f:
            chunk = f.read()
        out = cache_chunk(chunk, stats)
        with open(os.path.join(args.out_dir, os.path.basename(path)), "w",
                  encoding="utf-8", newline="\n") as f:
            f.write(out)
    print("cached %d functions, kept the globals in %d" %
          (stats.get("cached", 0), stats.get("kept_globals", 0)))
    for reason, n in sorted(stats.get("reasons", {}).items(), key=lambda x: -x[1])[:10]:
        print("  %5d  %s" % (n, reason))
    return 0


if __name__ == "__main__":
    sys.exit(main())
