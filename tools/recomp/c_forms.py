"""
Shorter C for what the lifter writes in general terms.

Division: DIV and IDIV of edx:eax by 32 bits are lifted as a 64-bit division
and a 64-bit remainder, which a 32-bit host gets from a library function each.
recomp_udiv32 and recomp_sdiv32 (recomp_types.h) divide in 32 bits when the
dividend fits, as it nearly always does, and give the same results. The 8 and
16-bit forms are plain 32-bit arithmetic already and stay.
"""
import re

_DIVISION = re.compile(
    r"\{ (?P<type>u?int64_t) _dividend = (?P<n>\(\((?P=type)\)(?:\(int32_t\))?edx << 32\) \| eax);"
    r" (?P<half>u?int32_t) _d = \((?P=half)\)(?P<divisor>\(.*\));"
    r"(?P<gap>\n[ ]*)eax = \(uint32_t\)(?P<q>\(_dividend / _d\)|\(\(int32_t\)\(_dividend / _d\)\));"
    r"\n[ ]*edx = \(uint32_t\)(?P<r>\(_dividend % _d\)|\(\(int32_t\)\(_dividend % _d\)\)); \}")


def _divide(m):
    signed = m["type"] == "int64_t"
    if signed != (m["half"] == "int32_t") or signed != m["q"].startswith("((int32_t)") \
            or signed != m["r"].startswith("((int32_t)") or signed != ("(int32_t)edx" in m["n"]):
        return m[0]
    call, back = ("(uint32_t)recomp_sdiv32", "(uint32_t)_r") if signed else ("recomp_udiv32", "_r")
    return ("{ %s _dividend = %s; %s _r, _d = (%s)%s;%seax = %s(_dividend, _d, &_r);%sedx = %s; }"
            % (m["type"], m["n"], m["half"], m["half"], m["divisor"], m["gap"], call, m["gap"], back))


def rewrite(text, stats=None):
    """The function text with the shorter forms. stats counts what was done
    ("division") and what looks like a division but has another shape
    ("division left"), which means the lifter's text has changed."""
    new = _DIVISION.sub(_divide, text)
    if stats is not None:
        done = new.count("recomp_udiv32(_dividend") + new.count("recomp_sdiv32(_dividend")
        stats["division"] = stats.get("division", 0) + done
        stats["division left"] = stats.get("division left", 0) + new.count("_dividend /")
    return new
