"""Pass reg_cache: guest registers kept in locals between calls (reg_cache.py).

The text tests pin the rewrite rules: every call that is not a known pure
helper is bracketed by a store and a reload, a tail call stores once and
returns, every return stores, and a function the pass cannot rewrite keeps the
globals. The behaviour test compiles one caller and one callee both ways and
checks that they leave the guest registers and memory identical. It skips
itself if no C compiler is on PATH.
"""
import os
import re
import subprocess
import sys
import tempfile

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.recomp.reg_cache import cache_chunk, cache_function  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
HEADER = os.path.join(ROOT, "templates", "runtime", "recomp_types.h")


def _fn(body, name="sub_00011000"):
    return "void %s(void)\n{\n%s\n}" % (name, body)


def test_call_is_bracketed_by_store_and_load():
    out = cache_function(_fn(
        "    eax = ecx + 1;\n"
        "    PUSH32(esp, 0x00011010u); RECOMP_ABI_CALL(0x00012000u, sub_00012000); /* call */\n"
        "    ecx = eax;"))
    assert ("{ RECOMP_REGS_STORE(); RECOMP_ABI_CALL(0x00012000u, sub_00012000); "
            "RECOMP_REGS_LOAD(); }") in out
    # push is a pure helper: it writes guest memory through the cached esp.
    assert "{ RECOMP_REGS_STORE(); PUSH32" not in out
    assert "uint32_t r_eax = g_eax, r_ecx = g_ecx, r_esp = g_esp;" in out
    assert "#define RECOMP_REGS_STORE() ((void)(g_eax = r_eax, g_ecx = r_ecx, g_esp = r_esp))" in out
    assert out.rstrip().endswith("#undef RECOMP_REGS_LOAD")


def test_only_named_registers_are_copied():
    out = cache_function(_fn("    edi = MEM32(esi);"))
    assert "uint32_t r_esi = g_esi, r_edi = g_edi;" in out
    assert "r_eax" not in out


def test_tail_call_stores_once_and_returns():
    out = cache_function(_fn("    eax = 1;\n    g_seh_ebp = ebp; sub_00013000(); return;"))
    assert "{ RECOMP_REGS_STORE(); sub_00013000(); return; }" in out
    assert "RECOMP_REGS_LOAD" not in out.split("{\n", 1)[1].split("#undef")[0].replace(
        "#define RECOMP_REGS_LOAD", "")


def test_every_return_stores():
    out = cache_function(_fn("    if (CMP_EQ(_fa, _fb)) return;\n    eax = 2;\n    return;"))
    assert out.count("{ RECOMP_REGS_STORE(); return; }") == 2


def test_conditional_call_keeps_its_condition():
    out = cache_function(_fn("    if (eax) sub_00013000();\n    eax = 0;"))
    assert "if (eax) { RECOMP_REGS_STORE(); sub_00013000(); RECOMP_REGS_LOAD(); }" in out


def test_indirect_call_reads_the_cached_stack_pointer():
    out = cache_function(_fn(
        "    { uint32_t _icall_esp = g_esp; { uint32_t _icall_target = eax; "
        "PUSH32(esp, 0x00011020u); RECOMP_ICALL_SAFE_AT(_icall_target, _icall_esp, 0x0001101Eu); } }"))
    assert "_icall_esp = esp;" in out
    assert "{ RECOMP_REGS_STORE(); RECOMP_ICALL_SAFE_AT(" in out


def test_setjmp_keeps_the_globals():
    out = cache_function(_fn(
        "    { int _sjv = setjmp(*recomp_setjmp_slot(MEM32(esp))); if (_sjv) { eax = (uint32_t)_sjv; } }"))
    assert "#define eax g_eax" in out and "#define eax r_eax" in out
    assert "RECOMP_REGS_STORE" not in out


def test_call_inside_an_expression_keeps_the_globals():
    out = cache_function(_fn(
        "    if (!recomp_guest_longjmp(MEM32(esp), MEM32(esp + 4))) { eax = 0; }"))
    assert "#define eax g_eax" in out


def test_division_helpers_are_pure():
    # div/idiv lift to recomp_udiv32/recomp_sdiv32 inside an assignment; they
    # touch no guest register, so the function keeps its cache.
    out = cache_function(_fn(
        "    uint32_t _r;\n"
        "    eax = recomp_udiv32(((uint64_t)edx << 32) | eax, ecx, &_r);\n"
        "    edx = _r;\n"
        "    sub_00012000();"))
    assert "#define eax g_eax" not in out
    assert "RECOMP_REGS_STORE(); sub_00012000();" in out


def test_comments_are_not_calls():
    out = cache_function(_fn("    eax = 1; /* see sub_00012000() */"))
    assert "RECOMP_REGS_STORE(); sub_" not in out


def test_chunk_defines_the_mode_once():
    chunk = ("/** chunk */\n\n#define RECOMP_GENERATED_CODE\n#include \"recomp_types.h\"\n\n"
             + _fn("    eax = 1;") + "\n\n" + _fn("    ecx = 2;", "sub_00011100") + "\n")
    out = cache_chunk(chunk)
    assert out.count("#define RECOMP_REG_CACHE") == 1
    assert out.index("#define RECOMP_REG_CACHE") < out.index("#include")
    assert cache_chunk(out) == out


def test_sse_and_mmx_registers_are_cached_too():
    out = cache_function(_fn(
        "    xmm1 = XMM_SCALAR(MEMF(esi));\n"
        "    mm2 = MMX_PADDB(mm2, mm2);\n"
        "    PUSH32(esp, 0x00011010u); RECOMP_ABI_CALL(0x00012000u, sub_00012000);\n"
        "    xmm0 = xmm1;"))
    assert "RecompXmm r_xmm0 = g_xmm0;" in out and "RecompXmm r_xmm1 = g_xmm1;" in out
    assert "RecompMmx r_mm2 = g_mm2;" in out and "r_xmm2" not in out
    assert "g_xmm1 = r_xmm1" in out and "r_mm2 = g_mm2" in out
    # A function that keeps the globals maps the vector names back as well.
    kept = cache_function(_fn("    if (!recomp_guest_longjmp(MEM32(esp), 0)) { xmm0 = xmm1; }"))
    assert "#define xmm0 g_xmm0" in kept and "#define xmm0 r_xmm0" in kept


def test_every_function_declares_the_local_memory_base():
    # Cached, register-free and kept-globals functions alike: in a
    # RECOMP_REG_CACHE chunk XBOX_PTR names the local, so each needs it first.
    for body in ("    eax = MEM32(ecx);", "    MEM32(0x1000u) = 1;",
                 "    if (!recomp_guest_longjmp(MEM32(esp), 0)) { eax = 0; }"):
        out = cache_function(_fn(body))
        head = out.index("{\n", out.index("void sub_00011000(void)"))
        assert out[head + 2:].lstrip().startswith("RECOMP_MEMBASE_DECL;")


def test_runtime_header_rebases_xbox_ptr_last():
    # After every static inline helper, which keeps the global form.
    text = open(HEADER, encoding="utf-8").read()
    assert text.rfind("static inline") < text.index('#include "recomp_opt.h"')
    names = open(HEADER.replace("recomp_types.h", "recomp_opt.h"), encoding="utf-8").read()
    assert not re.search(r"^static", names, re.M)
    at = names.index("#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + _rmb)")
    assert "#define RECOMP_MEMBASE_DECL" in names[at:]


def test_runtime_header_maps_names_to_locals_under_the_mode():
    names = open(HEADER.replace("recomp_types.h", "recomp_opt.h"), encoding="utf-8").read()
    block = names[names.index("defined(RECOMP_REG_CACHE)"):]
    block = block[:block.index("#if")]
    for r in ("eax", "ecx", "edx", "ebx", "esi", "edi", "esp"):
        assert re.search(r"#define %s r_%s\b" % (r, r), block)
    # The indirect-call failure paths write the global, right in both modes.
    assert not re.search(r"[;{] eax = 0;", open(HEADER, encoding="utf-8").read())


# -- behaviour ---------------------------------------------------------------

PRELUDE = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp;
static uint8_t g_mem[4096];
#define MEM32(a) (*(uint32_t *)(g_mem + ((uint32_t)(a) & 0xFFFu)))
#define PUSH32(sp, v) do { uint32_t _pv = (uint32_t)(v); (sp) -= 4; MEM32(sp) = _pv; } while (0)
#define RECOMP_ABI_CALL(va, fn) (fn)()
/* The real header makes it the function's copy of the memory base. */
#define RECOMP_MEMBASE_DECL const uintptr_t _rmb = 0; (void)_rmb
#ifdef RECOMP_REG_CACHE
#define eax r_eax
#define ecx r_ecx
#define edx r_edx
#define ebx r_ebx
#define esi r_esi
#define edi r_edi
#define esp r_esp
#else
#define eax g_eax
#define ecx g_ecx
#define edx g_edx
#define ebx g_ebx
#define esi g_esi
#define edi g_edi
#define esp g_esp
#endif
void sub_00012000(void);
void sub_00011000(void);
"""

# Callee: reads its argument from the guest stack, clobbers eax/ecx/edx,
# keeps ebx (callee-saved), pops its return address.
CALLEE = _fn(
    "    eax = MEM32(esp + 4) * 3;\n"
    "    ecx = ebx ^ 0x55u;\n"
    "    edx = eax + ecx;\n"
    "    MEM32(0x100) = edx;\n"
    "    if (eax > 1000u) return;\n"
    "    esp = esp + 4;\n"
    "    return;", "sub_00012000")

# Caller: live values in ebx/esi across the call, uses the callee's eax.
CALLER = _fn(
    "    ebx = 7u; esi = MEM32(0x200);\n"
    "    PUSH32(esp, esi);\n"
    "    PUSH32(esp, 0x00011010u); RECOMP_ABI_CALL(0x00012000u, sub_00012000);\n"
    "    esp = esp + 4;\n"
    "    edi = eax + ebx + esi;\n"
    "    MEM32(0x104) = edi;\n"
    "    if (edi & 1u) { eax = 0; sub_00012000(); return; }\n"
    "    return;")

MAIN = r"""
int main(void) {
    unsigned i;
    for (i = 0; i < 6; i++) {
        memset(g_mem, 0, sizeof g_mem);
        MEM32(0x200) = 10u + i * 97u;
        g_esp = 0x800; g_eax = g_ecx = g_edx = g_ebx = g_esi = g_edi = 0;
        sub_00011000();
        printf("%u %u %u %u %u %u %u %u %u\n", g_eax, g_ecx, g_edx, g_ebx, g_esi,
               g_edi, g_esp, MEM32(0x100), MEM32(0x104));
    }
    return 0;
}
"""


def _run(src, tmp, tag):
    from tools.recomp import c_fixture
    cc = c_fixture.compiler()
    c = os.path.join(tmp, tag + ".c")
    exe = os.path.join(tmp, tag + (".exe" if os.name == "nt" else ""))
    with open(c, "w", encoding="utf-8") as f:
        f.write(src)
    subprocess.run(c_fixture.command(cc, [c], exe), check=True, cwd=tmp,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return subprocess.run([exe], check=True, capture_output=True, text=True).stdout


def test_cached_code_behaves_like_the_globals():
    from tools.recomp import c_fixture
    if not c_fixture.compiler():
        pytest.skip("no C compiler on PATH")
    plain = PRELUDE + CALLEE + "\n" + CALLER + "\n" + MAIN
    cached = ("#define RECOMP_REG_CACHE\n" + PRELUDE
              + cache_function(CALLEE) + "\n" + cache_function(CALLER) + "\n" + MAIN)
    assert "RECOMP_REGS_STORE(); RECOMP_ABI_CALL" in cached
    with tempfile.TemporaryDirectory() as tmp:
        want = _run(plain, tmp, "plain")
        got = _run(cached, tmp, "cached")
    assert want.strip() and got == want
