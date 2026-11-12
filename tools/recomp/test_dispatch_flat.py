"""
Self-check for the dispatch hash that recomp_dispatch_init() builds.

Run: py -3 tools/recomp/test_dispatch_flat.py

(The file keeps the name of the directly-indexed "flat" table the hash
replaced.)

This one actually compiles and runs the generated C, because the thing being
tested IS generated C on the hottest path in the program -- every indirect call
in the title goes through recomp_lookup. A Python-level check that the right
text was emitted would not catch a probe that stops early, a wrapped index or a
missed empty slot, which are exactly the mistakes available here.

The property that matters: the hash and the binary search must return the same
answer for every address, including absent ones and the empty-slot marker. The
hash is only a safe optimisation if it is indistinguishable.

Skips itself if no C compiler is on PATH.
"""

import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.recomp.translator import BatchTranslator  # noqa: E402


def _find_cc():
    from tools.recomp.c_fixture import compiler
    return compiler()


# Deliberately awkward: a sparse span with a big hole, a first and a last entry
# whose offsets exercise both ends of the bounds check.
TRANSLATIONS = [
    (0x00011000, "f_a", None),
    (0x00011004, "f_b", None),
    (0x00012000, "f_c", None),
    (0x000203FC, "f_d", None),
]

HARNESS = r"""
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t);
int    recomp_dispatch_init(void);
size_t recomp_dispatch_flat_bytes(void);

void f_a(void) {} void f_b(void) {} void f_c(void) {} void f_d(void) {}

static const uint32_t known[] = {0x00011000,0x00011004,0x00012000,0x000203FC};
static const uint32_t absent[] = {
    0x00000000, 0x00000004, 0x00010FFF, 0x00011001, 0x00011008,
    0x00011FFF, 0x000203FB, 0x000203FD, 0x00020400, 0xFFFFFFFF,
    0xFE000000, 0x7FFFFFFF, 0x80000000
};

int main(void) {
    recomp_func_t before_known[4], before_absent[13];
    size_t i;
    /* search path first -- init has not been called yet */
    if (recomp_dispatch_flat_bytes() != 0) { printf("FAIL: hash before init\n"); return 1; }
    for (i = 0; i < 4;  i++) before_known[i]  = recomp_lookup(known[i]);
    for (i = 0; i < 13; i++) before_absent[i] = recomp_lookup(absent[i]);

    for (i = 0; i < 4; i++)
        if (!before_known[i]) { printf("FAIL: search missed %08X\n", known[i]); return 1; }
    for (i = 0; i < 13; i++)
        if (before_absent[i]) { printf("FAIL: search invented %08X\n", absent[i]); return 1; }

    if (!recomp_dispatch_init()) { printf("FAIL: init returned 0\n"); return 1; }
    if (recomp_dispatch_flat_bytes() == 0) { printf("FAIL: no hash bytes\n"); return 1; }
    if (!recomp_dispatch_init()) { printf("FAIL: re-init returned 0\n"); return 1; }

    /* the hash must be indistinguishable from the search */
    for (i = 0; i < 4; i++)
        if (recomp_lookup(known[i]) != before_known[i]) {
            printf("FAIL: hash disagrees at %08X\n", known[i]); return 1; }
    for (i = 0; i < 13; i++)
        if (recomp_lookup(absent[i]) != before_absent[i]) {
            printf("FAIL: hash disagrees at absent %08X\n", absent[i]); return 1; }

    if (recomp_lookup(0x00011000) != (recomp_func_t)f_a) { printf("FAIL: wrong fn\n"); return 1; }
    if (recomp_lookup(0x000203FC) != (recomp_func_t)f_d) { printf("FAIL: wrong last fn\n"); return 1; }
    printf("OK hash=%zu bytes\n", recomp_dispatch_flat_bytes());
    return 0;
}
"""


def test_generated_dispatch_flat_matches_binary_search():
    cc = _find_cc()
    if not cc:
        import pytest
        pytest.skip('no C compiler on PATH')
    with tempfile.TemporaryDirectory() as tmp:
        # The generated file includes the per-title funcs header; a stub is
        # enough, the harness provides the real symbols.
        with open(os.path.join(tmp, "recomp_funcs.h"), "w") as f:
            f.write("#include <stdint.h>\n#include <stddef.h>\n"
                    "void f_a(void); void f_b(void); void f_c(void); void f_d(void);\n")
        disp = os.path.join(tmp, "recomp_dispatch.c")
        BatchTranslator._write_dispatch_table(
            object.__new__(BatchTranslator), TRANSLATIONS, disp, "recomp_funcs.h")

        src = open(disp).read()
        assert "recomp_dispatch_init" in src, "generator did not emit the hash"
        # The hash replaced a table of one pointer per byte of code span.
        assert "g_flat" not in src, src[:400]

        hp = os.path.join(tmp, "harness.c")
        with open(hp, "w") as f:
            f.write(HARNESS)
        exe = os.path.join(tmp, "t.exe")
        from tools.recomp.c_fixture import command
        r = subprocess.run(command(cc, [hp, disp], exe, include_dirs=[tmp]),
                           cwd=tmp, capture_output=True, text=True)
        assert r.returncode == 0, (r.stdout + r.stderr)[-2000:]
        r = subprocess.run([exe], capture_output=True, text=True)
        assert r.returncode == 0, r.stdout + r.stderr
        assert r.stdout.startswith("OK"), r.stdout
        print("     " + r.stdout.strip())


# Many functions, laid out like real code: mostly 16-byte aligned starts a few
# bytes to a few hundred apart, with dense clusters (short thunks) that collide
# in the low bits, and a gap. The harness compares the hash with the binary
# search at every byte of the span and around it, so a probe sequence that
# stops early or wraps wrong shows up as a disagreement.
def _many_translations():
    vas, va, seed = [], 0x00011000, 12345
    for i in range(3000):
        seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
        if i == 1500:
            va += 0x40000                    # a hole in the code span
        step = 4 if i % 97 < 6 else 16 * (1 + (seed >> 8) % 24)
        vas.append(va)
        va += step
    return [(v, "g_%d" % i, None) for i, v in enumerate(vas)]


MANY_HARNESS = r"""
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t);
int    recomp_dispatch_init(void);
size_t recomp_dispatch_flat_bytes(void);

int main(int argc, char **argv) {
    uint32_t lo, hi, n, i, found = 0;
    static const uint32_t edge[] = {0, 1, 0x7FFFFFFF, 0x80000000,
                                    0xFFFFFFFE, 0xFFFFFFFF};
    recomp_func_t *before, before_edge[6];
    if (argc < 3) { printf("FAIL: usage\n"); return 1; }
    lo = (uint32_t)strtoul(argv[1], NULL, 16);
    hi = (uint32_t)strtoul(argv[2], NULL, 16);
    n = hi - lo;
    before = (recomp_func_t *)malloc(n * sizeof *before);
    if (!before) { printf("FAIL: no memory\n"); return 1; }
    for (i = 0; i < n; i++) before[i] = recomp_lookup(lo + i);
    for (i = 0; i < 6; i++) before_edge[i] = recomp_lookup(edge[i]);
    if (!recomp_dispatch_init()) { printf("FAIL: init returned 0\n"); return 1; }
    for (i = 0; i < n; i++) {
        if (recomp_lookup(lo + i) != before[i]) {
            printf("FAIL: hash disagrees at %08X\n", lo + i); return 1; }
        found += before[i] != NULL;
    }
    for (i = 0; i < 6; i++)
        if (recomp_lookup(edge[i]) != before_edge[i] || before_edge[i]) {
            printf("FAIL: edge %08X\n", edge[i]); return 1; }
    printf("OK %u found, hash=%zu bytes\n", found, recomp_dispatch_flat_bytes());
    return 0;
}
"""


def test_hash_matches_binary_search_at_every_address():
    cc = _find_cc()
    if not cc:
        import pytest
        pytest.skip('no C compiler on PATH')
    many = _many_translations()
    with tempfile.TemporaryDirectory() as tmp:
        # Distinct bodies, so no two functions can be folded into one address
        # and a lookup that returns a neighbour's function cannot pass.
        with open(os.path.join(tmp, "recomp_funcs.h"), "w") as f:
            f.write("#include <stdint.h>\n#include <stddef.h>\n"
                    + "".join("void %s(void);\n" % name for _, name, _ in many))
        with open(os.path.join(tmp, "funcs.c"), "w") as f:
            f.write("volatile int g_sink;\n" + "".join(
                "void %s(void) { g_sink = %d; }\n" % (name, i)
                for i, (_, name, _) in enumerate(many)))
        disp = os.path.join(tmp, "recomp_dispatch.c")
        BatchTranslator._write_dispatch_table(
            object.__new__(BatchTranslator), many, disp, "recomp_funcs.h")
        hp = os.path.join(tmp, "harness.c")
        with open(hp, "w") as f:
            f.write(MANY_HARNESS)
        exe = os.path.join(tmp, "t.exe")
        from tools.recomp.c_fixture import command
        r = subprocess.run(
            command(cc, [hp, disp, os.path.join(tmp, "funcs.c")], exe,
                    include_dirs=[tmp]),
            cwd=tmp, capture_output=True, text=True)
        assert r.returncode == 0, (r.stdout + r.stderr)[-2000:]
        lo, hi = many[0][0] - 0x100, many[-1][0] + 0x100
        r = subprocess.run([exe, "%X" % lo, "%X" % hi],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stdout + r.stderr
        assert r.stdout.startswith("OK %d found" % len(many)), r.stdout
        print("     " + r.stdout.strip())


def test_empty_translation_set_keeps_the_search():
    with tempfile.TemporaryDirectory() as tmp:
        disp = os.path.join(tmp, "d.c")
        BatchTranslator._write_dispatch_table(
            object.__new__(BatchTranslator), [], disp, "recomp_funcs.h")
        src = open(disp).read()
        assert "g_recomp_table_size = 0;" in src, src[:400]
        assert "if (!g_recomp_table_size) return 0;" in src


def test_reserved_name_mangled_everywhere():
    # The recompiled image carries its own CRT; Black's function named
    # `onexit` clashed with UCRT's onexit_t __cdecl onexit(onexit_t) (C2373)
    # in the dispatch TU, which includes <stdlib.h>. The identifier, its
    # forward declaration, every call site and the dispatch row must share one
    # mangled name.
    from tools.recomp.lifter import _func_ident

    assert _func_ident(0x000A1C60, "onexit") == "onexit_000A1C60"
    assert _func_ident(0x000A1C60, "sub_000A1C60") == "sub_000A1C60"
    assert _func_ident(0x000A1C60, None) == "sub_000A1C60"


def test_win32_api_name_mangled():
    # Nightfire re-exports shims named exactly like the Win32 APIs they wrap;
    # `void CreateThread(void)` collides with kernel32.lib's import at link
    # time (LNK2005). The host export names come from data/win32_api_names.txt.
    from tools.recomp.lifter import _func_ident, _WIN32_EXPORTS

    assert "CreateThread" in _WIN32_EXPORTS
    assert "QueryPerformanceCounter" in _WIN32_EXPORTS
    assert _func_ident(0x0006B1B0, "CreateThread") == "CreateThread_0006B1B0"
    assert _func_ident(0x0006B1B0, "sub_0006B1B0") == "sub_0006B1B0"


def test_reserved_dispatch_row_uses_mangled_name():
    with tempfile.TemporaryDirectory() as tmp:
        disp = os.path.join(tmp, "d.c")
        BatchTranslator._write_dispatch_table(
            object.__new__(BatchTranslator),
            [(0x000A1C60, "onexit_000A1C60", "void onexit_000A1C60(void) {}")],
            disp, "recomp_funcs.h")
        src = open(disp).read()
        assert "(recomp_func_t)onexit_000A1C60" in src


def _run():
    fns = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for fn in fns:
        fn()
        print("  ok  %s" % fn.__name__)
    print("%d checks passed" % len(fns))


if __name__ == "__main__":
    _run()
