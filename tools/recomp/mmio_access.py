"""Device-aware memory accesses for functions that drive hardware registers.

The lifted code reads and writes guest memory through plain host pointers
(``MEM32(addr)``). A device register that needs semantics (an answer to a read,
an action on a write) is therefore a page the runtime leaves inaccessible: the
access faults, a vectored handler decodes the instruction, services it against
the device model and steps over it. That costs a kernel trap and a dispatch,
around a microsecond or more, per access.

Most code never touches a device and pays nothing. A few functions -- an XDK
audio library loading filter coefficients through the APU's command FIFO, a
USB host-controller driver -- touch device registers tens of thousands of
times a second. For those, ``--mmio-functions`` of tools.recomp.optimize emits
device-aware accessors instead:

    MEM32(a)          ->  MEMIO32(a)            (a read)
    MEM32(a) = v;     ->  MEMIO32_W(a, v);      (a write)

The accessors (recomp_types.h) test the address: ordinary memory takes the
plain pointer as before; a device address goes straight to the runtime's
device dispatch (``xbox_MmioRead`` / ``xbox_MmioWrite``), which serves the
models it can reach directly and otherwise makes the plain access, faulting
exactly as before. The lifted code's behaviour does not change, only the path
an access takes.

The rewrite works on the C text of one function, which the lifter produces in
two forms only: reads ``MEMn(expr)`` and statements ``MEMn(expr) = rhs;``. It
leaves comments and string literals alone, and rewrites nested accesses in
the address and the right-hand side too.
"""

import re

# The accessors the lifter emits (recomp_types.h), not part of a longer name.
_TOKEN = re.compile(r"(?<![A-Za-z0-9_])(S?MEM(?:8|16|32|64|F|D))\(")


def _skip_literal(text, i):
    """If text[i] starts a comment or a string/char literal, return the index
    just past it; otherwise return i."""
    if text.startswith("/*", i):
        end = text.find("*/", i + 2)
        return len(text) if end < 0 else end + 2
    if text.startswith("//", i):
        end = text.find("\n", i)
        return len(text) if end < 0 else end
    if text[i] in "\"'":
        q = text[i]
        j = i + 1
        while j < len(text):
            if text[j] == "\\":
                j += 2
                continue
            if text[j] == q:
                return j + 1
            j += 1
        return len(text)
    return i


def _match_paren(text, open_idx):
    """Index of the ')' matching the '(' at open_idx, skipping literals."""
    depth = 0
    i = open_idx
    while i < len(text):
        j = _skip_literal(text, i)
        if j != i:
            i = j
            continue
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise ValueError("unbalanced parentheses in lifted code")


def _statement_end(text, i):
    """Index of the ';' that ends the expression starting at i (depth 0)."""
    depth = 0
    while i < len(text):
        j = _skip_literal(text, i)
        if j != i:
            i = j
            continue
        c = text[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == ";" and depth == 0:
            return i
        i += 1
    raise ValueError("store without a terminating ';' in lifted code")


def rewrite_mmio_accesses(text):
    """Return text with every guest memory access made device-aware."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        j = _skip_literal(text, i)
        if j != i:
            out.append(text[i:j])
            i = j
            continue
        m = _TOKEN.match(text, i)
        if not m:
            out.append(text[i])
            i += 1
            continue
        name = m.group(1)
        open_idx = m.end() - 1
        close_idx = _match_paren(text, open_idx)
        addr = rewrite_mmio_accesses(text[open_idx + 1:close_idx])
        k = close_idx + 1
        while k < n and text[k] in " \t":
            k += 1
        io = name.replace("MEM", "MEMIO", 1)
        if k < n and text[k] == "=" and not text.startswith("==", k):
            end = _statement_end(text, k + 1)
            rhs = rewrite_mmio_accesses(text[k + 1:end]).strip()
            out.append(f"{io}_W({addr}, {rhs})")
            i = end            # the ';' is copied on the next turn
        else:
            out.append(f"{io}({addr})")
            i = close_idx + 1
    return "".join(out)
