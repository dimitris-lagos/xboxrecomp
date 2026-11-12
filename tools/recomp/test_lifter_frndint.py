"""FRNDINT must round under the guest's x87 rounding control, not the host's.

It was lifted as `rint(fp_top())`, which rounds in the HOST's mode -- nearest,
always, because the guest's `fldcw` only ever reaches g_fp_control_word. MSVC's
floor() and ceil() are `_ctrlfp(RC=down/up); _frnd(); _ctrlfp(old)`, and
_frnd is a bare frndint, so both of them rounded to nearest: floor of 2.7 was 3.
A title that indexes a keyframe table with floor() and ceil() then reads one
key past the end once per animation loop.

The emitted text is checked here, and the helper is compiled and run: a text
check cannot tell a correct nearest-even from one that rounds halves up.
"""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from .disasm import Instruction
from .lifter import Lifter

_ROOT = Path(__file__).resolve().parents[2]


class FrndintLiftTest(unittest.TestCase):
    def test_frndint_reads_the_guest_control_word(self):
        insn = Instruction(0x0017EEDB, 2, "frndint", "", "")
        insn.operands = []
        out = "\n".join(Lifter().lift_instruction(insn))
        self.assertIn("fp_top() = recomp_frndint(fp_top(), g_fp_control_word);", out)
        self.assertNotIn("rint(fp_top())", out.replace("recomp_frndint(fp_top()", ""))


class FrndintRuntimeTest(unittest.TestCase):
    def test_each_rounding_control_rounds_its_own_way(self):
        from .c_fixture import compiler, command
        cc = compiler()
        if not cc:
            self.skipTest("no C compiler available")
        source = r'''
#include <stdint.h>
#include <math.h>
#include "recomp_types.h"

ptrdiff_t g_xbox_mem_offset;

#define NEAR 0x037Fu   /* the x87 default: RC=00 */
#define DOWN 0x077Fu   /* RC=01, what floor() loads */
#define UP   0x0B7Fu   /* RC=10, what ceil() loads */
#define CHOP 0x0F7Fu   /* RC=11 */

int main(void) {
    /* The defect: floor and ceil of a fraction above one half. */
    if (recomp_frndint(59.6, DOWN) != 59.0) return __LINE__;
    if (recomp_frndint(59.6, UP)   != 60.0) return __LINE__;
    if (recomp_frndint(59.4, UP)   != 60.0) return __LINE__;
    if (recomp_frndint(-2.5, DOWN) != -3.0) return __LINE__;
    if (recomp_frndint(-2.5, UP)   != -2.0) return __LINE__;
    if (recomp_frndint(-2.7, CHOP) != -2.0) return __LINE__;
    if (recomp_frndint(2.7, CHOP)  !=  2.0) return __LINE__;
    /* Nearest-even: halves go to the even neighbour. */
    if (recomp_frndint(2.5, NEAR)  !=  2.0) return __LINE__;
    if (recomp_frndint(3.5, NEAR)  !=  4.0) return __LINE__;
    if (recomp_frndint(-1.5, NEAR) != -2.0) return __LINE__;
    if (recomp_frndint(2.4, NEAR)  !=  2.0) return __LINE__;
    /* Integral values, huge values and non-finite values pass through. */
    if (recomp_frndint(60.0, DOWN) != 60.0) return __LINE__;
    if (recomp_frndint(60.0, UP)   != 60.0) return __LINE__;
    if (recomp_frndint(1e300, UP) != 1e300) return __LINE__;
    if (!isnan(recomp_frndint((double)NAN, DOWN))) return __LINE__;
    if (recomp_frndint((double)INFINITY, CHOP) != (double)INFINITY) return __LINE__;
    /* A zero result keeps the operand's sign. */
    if (!signbit(recomp_frndint(-0.3, NEAR))) return __LINE__;
    if (!signbit(recomp_frndint(-0.7, UP)))   return __LINE__;
    if (signbit(recomp_frndint(0.3, DOWN)))   return __LINE__;
    /* FIST shares the rounding, and keeps its integer indefinite. */
    if (recomp_fist(59.6, DOWN, 32) != 59) return __LINE__;
    if (recomp_fist(59.6, NEAR, 32) != 60) return __LINE__;
    if (recomp_fist((double)NAN, NEAR, 32) != INT32_MIN) return __LINE__;
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="frndint-runtime-") as tmp:
            tmp = Path(tmp)
            src, exe = tmp / "test.c", tmp / "test.exe"
            src.write_text(source, encoding="utf-8")
            built = subprocess.run(
                command(cc, [src], exe,
                        include_dirs=[_ROOT / "templates" / "runtime"],
                        gnu_flags=['-std=c11', '-Wall', '-Wextra', '-Werror']
                            + ([] if os.name == 'nt' else ['-lm'])),
                cwd=tmp, capture_output=True, text=True)
            self.assertEqual(0, built.returncode, built.stdout + built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(0, ran.returncode,
                             f"check on line {ran.returncode} failed")

    def test_matches_the_library_rounding_bit_for_bit(self):
        # recomp_frndint rounds through an integer conversion instead of
        # floor/ceil/trunc/fmod. Same results to the bit, sign of zero
        # included, at the edges (halves, the last fractions below 2^52, tiny
        # and subnormal values) and on random doubles of every magnitude.
        from .c_fixture import compiler, command
        cc = compiler()
        if not cc:
            self.skipTest("no C compiler available")
        source = r'''
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "recomp_types.h"

ptrdiff_t g_xbox_mem_offset;

static double reference(double v, int rc) {
    double r;
    if (!isfinite(v)) return v;
    if (rc == 1) r = floor(v);
    else if (rc == 2) r = ceil(v);
    else if (rc == 3) r = trunc(v);
    else {
        double lo = floor(v), f = v - lo;
        r = lo;
        if (f > 0.5 || (f == 0.5 && fmod(lo, 2.0) != 0.0)) r = lo + 1.0;
    }
    return r == 0.0 ? copysign(0.0, v) : r;
}

static uint64_t bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static double from_bits(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }

static int check(double v) {
    int rc;
    for (rc = 0; rc < 4; rc++) {
        double got = recomp_frndint(v, (uint16_t)(0x037Fu | (rc << 10)));
        double want = reference(v, rc);
        if (bits(got) != bits(want) && !(isnan(got) && isnan(want))) {
            printf("%a rc %d: %a, want %a\n", v, rc, got, want);
            return 1;
        }
    }
    return 0;
}

int main(void) {
    static const double edge[] = {
        0.0, 0.5, 1.5, 2.5, 0.49999999999999994, 0.5000000000000001,
        1.0, 4503599627370495.5, 4503599627370494.5, 4503599627370496.0,
        4503599627370497.0, 9007199254740993.0, 1e-310, 4.9e-324, 1e300,
        2147483647.5, 2147483648.5, 9.2233720368547758e18,
    };
    uint64_t x = 0x9E3779B97F4A7C15ull;
    unsigned i;
    for (i = 0; i < sizeof edge / sizeof edge[0]; i++) {
        if (check(edge[i]) || check(-edge[i])) return 1;
        if (check(nextafter(edge[i], 0.0)) || check(-nextafter(edge[i], 0.0)))
            return 1;
    }
    if (check((double)INFINITY) || check(-(double)INFINITY) || check((double)NAN))
        return 1;
    for (i = 0; i < 2000000; i++) {
        /* xorshift64: random bit patterns cover every exponent; scaled
         * values cover the fractions that matter most. */
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        if (check(from_bits(x))) return 1;
        if (check((double)(int64_t)(x >> 11) / 4096.0 - 1e12)) return 1;
        if (check((double)(x >> 40) / 8.0 * ((x & 1) ? -1.0 : 1.0))) return 1;
    }
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="frndint-ref-") as tmp:
            tmp = Path(tmp)
            src, exe = tmp / "test.c", tmp / "test.exe"
            src.write_text(source, encoding="utf-8")
            built = subprocess.run(
                command(cc, [src], exe,
                        include_dirs=[_ROOT / "templates" / "runtime"],
                        gnu_flags=['-std=c11']
                            + ([] if os.name == 'nt' else ['-lm'])),
                cwd=tmp, capture_output=True, text=True)
            self.assertEqual(0, built.returncode, built.stdout + built.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True,
                                 timeout=120)
            self.assertEqual(0, ran.returncode, ran.stdout)


if __name__ == "__main__":
    unittest.main()
