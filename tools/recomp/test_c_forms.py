"""
Self-check for c_forms: the lifter's own divisions change, nothing else does.

Run: py -3 tools/recomp/test_c_forms.py
"""
import os
import sys

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.recomp import c_forms  # noqa: E402

UNSIGNED = """    { uint64_t _dividend = ((uint64_t)edx << 32) | eax; uint32_t _d = (uint32_t)(MEM32(eax + 8));
      eax = (uint32_t)(_dividend / _d);
      edx = (uint32_t)(_dividend % _d); }"""
SIGNED = """    { int64_t _dividend = ((int64_t)(int32_t)edx << 32) | eax; int32_t _d = (int32_t)(ecx);
      eax = (uint32_t)((int32_t)(_dividend / _d));
      edx = (uint32_t)((int32_t)(_dividend % _d)); }"""


def test_both_divisions():
    stats = {}
    assert c_forms.rewrite(UNSIGNED + "\n" + SIGNED, stats) == """\
    { uint64_t _dividend = ((uint64_t)edx << 32) | eax; uint32_t _r, _d = (uint32_t)(MEM32(eax + 8));
      eax = recomp_udiv32(_dividend, _d, &_r);
      edx = _r; }
    { int64_t _dividend = ((int64_t)(int32_t)edx << 32) | eax; int32_t _r, _d = (int32_t)(ecx);
      eax = (uint32_t)recomp_sdiv32(_dividend, _d, &_r);
      edx = (uint32_t)_r; }"""
    assert stats == {"division": 2, "division left": 0}


@pytest.mark.parametrize("text", [
    UNSIGNED.replace("(uint32_t)(_dividend / _d)", "(uint32_t)(_dividend / (_d))"),
    UNSIGNED.replace("% _d); }", "% _d); _flags = 0; }"),
    SIGNED.replace("(int64_t)(int32_t)edx", "(int64_t)edx"),
    SIGNED.replace("edx = (uint32_t)((int32_t)(_dividend % _d))", "edx = (uint32_t)(_dividend % _d)"),
])
def test_another_shape_stays_and_is_told(text):
    stats = {}
    assert c_forms.rewrite(text, stats) == text
    assert stats == {"division": 0, "division left": 1}


def test_narrow_divisions_are_not_ours():
    text = ("{ uint32_t _n = LO16(eax), _d = (uint8_t)(LO8(ecx));\n"
            "  SET_LO8(eax, _n / _d); SET_HI8(eax, _n % _d); } /* div r/m8 */")
    stats = {}
    assert c_forms.rewrite(text, stats) == text
    assert stats == {"division": 0, "division left": 0}


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q"]))
