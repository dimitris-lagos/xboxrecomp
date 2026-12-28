"""sse_forms: scalar SSE forms for hosts without SSE2, the same bits as before."""

import platform
import subprocess
from pathlib import Path

import pytest

from tools.recomp import c_fixture
from tools.recomp import reg_liveness as rl
from tools.recomp import sse_fold_check as fc
from tools.recomp import sse_forms as sf

ROOT = Path(__file__).resolve().parents[2]
DECL = "    float _fca = 0.0f, _fcb = 0.0f;"
LEAVE = "    { RECOMP_REGS_STORE(); return; } /* ret */"


def analysed(body, leave=0):
    """A body as a function nobody calls: (its Function with liveness, the body)."""
    body = ["    RECOMP_MEMBASE_DECL;"] + list(body)
    f = rl.Function("sub_00010000", body, True)
    f.leave = leave
    rl.Tree({f.name: f}, set(), set()).solve()
    return f, body


def test_second_operand_becomes_a_memory_operand():
    assert sf.mem_operands("    xmm0 = XMN_SUB_SS(xmm0, XMN_LOAD_SS(esi + 0x20C)); /* subss */") \
        == "    xmm0 = XMN_SUB_SS(xmm0, XMN_MEM_SS(esi + 0x20C)); /* subss */"
    assert sf.mem_operands("    xmm1 = XMN_MUL_SS(xmm1, XMN_LOAD_SS_STACK(esp + 8)); /* mulss */") \
        == "    xmm1 = XMN_MUL_SS(xmm1, XMN_MEM_SS_STACK(esp + 8)); /* mulss */"


def test_first_operand_and_square_root_keep_their_load():
    for line in ("    xmm0 = XMN_LOAD_SS(esi + 4); /* movss */",
                 "    xmm0 = _mm_move_ss(xmm0, _mm_sqrt_ss(XMN_LOAD_SS(eax))); /* sqrtss */",
                 "    xmm2 = XMN_MUL(xmm2, XMN_LOAD(ecx)); /* mulps */"):
        assert sf.mem_operands(line) == line


def test_jump_after_the_compare_takes_the_operands():
    lines, count = sf.compares([
        DECL, "    (void)_fca; (void)_fcb;",
        "    _fca = XMN_GET(xmm0); _fcb = MEMF(esi + 0x3D4); /* comiss */",
        "    if (!(_fca > _fcb)) goto loc_00010010; /* jbe */",
        "    _fca = XMN_GET(xmm2); _fcb = XMN_GET(xmm1); /* comiss */",
        "    if ((_fca >= _fcb)) { g_fp_top = (g_fp_top + 1u) & 7u; goto loc_00010020; } /* jae */",
        "    _fca = XMN_GET(xmm2); _fcb = MEMF_STACK(esp + 0x10); /* ucomiss */",
        "    if ((_fca > _fcb)) goto loc_00010030; /* ja */"])
    assert count == 3
    assert lines[:2] == ["    XMN_FCMP_DECL;", "    (void)_fca; (void)_fcb;"]
    assert lines[2] == "    _fca = XMN_FCMP_REG(xmm0); _fcb = XMN_FCMP_MEM(esi + 0x3D4); /* comiss */"
    assert lines[3] == ("    if (!XMN_FCMP_GT(XMN_FCMP_REG(xmm0), XMN_FCMP_OP(esi + 0x3D4))) "
                        "goto loc_00010010; /* jbe */")
    assert lines[5] == ("    if (XMN_FCMP_GE(XMN_FCMP_REG(xmm2), XMN_FCMP_REG(xmm1))) "
                        "{ g_fp_top = (g_fp_top + 1u) & 7u; goto loc_00010020; } /* jae */")
    assert lines[7] == ("    if (XMN_FCMP_GT(XMN_FCMP_REG(xmm2), XMN_FCMP_OP_STACK(esp + 0x10))) "
                        "goto loc_00010030; /* ja */")


def test_flag_read_elsewhere_uses_the_saved_values():
    lines, _ = sf.compares([
        DECL,
        "    _fca = XMN_GET(xmm0); _fcb = MEMF(eax); /* ucomiss */",
        "    if (!(_fca > _fcb)) goto loc_00010010; /* jbe */",
        "    if (!(_fca >= _fcb)) goto loc_00010020; /* jb */",
        "",
        "loc_00010010: ;",
        "    if ((_fca > _fcb)) goto loc_00010030; /* ja */",
        "    eax = (eax & 0xFFFF00FFu) | ((uint32_t)((((_fca == _fcb || (_fca != _fca || _fcb != _fcb))) "
        "? 0x40u : 0u) | (((_fca != _fca || _fcb != _fcb)) ? 0x04u : 0u) | ((!(_fca >= _fcb)) ? 0x01u : 0u)) << 8);"])
    assert "XMN_FCMP_OP(eax)" in lines[2]
    assert lines[3] == "    if (!(XMN_FCMP_GE(_fca, _fcb))) goto loc_00010020; /* jb */"
    # after a label the flags may come from another compare
    assert lines[6] == "    if ((XMN_FCMP_GT(_fca, _fcb))) goto loc_00010030; /* ja */"
    assert "((XMN_FCMP_EQ(_fca, _fcb) || XMN_FCMP_UNORD(_fca, _fcb)))" in lines[7]
    assert "((XMN_FCMP_UNORD(_fca, _fcb)) ? 0x04u" in lines[7] and "(!(XMN_FCMP_GE(_fca, _fcb)))" in lines[7]


def test_function_with_a_use_not_understood_keeps_its_floats():
    before = [DECL, "    _fca = XMN_GET(xmm0); _fcb = MEMF(eax); /* comiss */",
              "    if ((_fca > _fcb)) goto loc_00010010;", "    MEMF(ecx) = _fca;"]
    assert sf.compares(before) == (before, 0)


def operands(body, level=None):
    f, body = analysed([sf.mem_operands(line) for line in body] + [LEAVE])
    return sorted(i - 1 for i in sf.merged_operands(f, body, level))


def test_address_read_twice_with_no_store_between_is_one_operand():
    # the compiler would load the sixteen bytes once and keep them in a register
    assert operands(["    xmm0 = XMN_MUL_SS(xmm0, XMN_LOAD_SS(esi + 4));",
                     "    xmm1 = XMN_MUL_SS(xmm1, XMN_LOAD_SS(esi + 4));",
                     "    xmm2 = XMN_MUL_SS(xmm2, XMN_LOAD_SS(esi + 8));"]) == [1]


def test_store_through_another_base_or_a_new_register_value_separates_them():
    assert operands(["    xmm0 = XMN_MUL_SS(xmm0, XMN_LOAD_SS(esi + 4));",
                     "    XMN_STORE_SS(edi, xmm0); /* movss */",
                     "    xmm1 = XMN_MUL_SS(xmm1, XMN_LOAD_SS(esi + 4));",
                     "    esi = MEM32(esi);",
                     "    xmm1 = XMN_MUL_SS(xmm1, XMN_LOAD_SS(esi + 4));",
                     "    PUSH32(esp, eax);",
                     "    xmm1 = XMN_MUL_SS(xmm1, XMN_LOAD_SS(esi + 4));"]) == []


def test_store_beside_the_address_does_not_separate_them():
    # one base, another offset: the compiler knows the store cannot change the value
    assert operands(["    xmm0 = XMN_ADD_SS(xmm0, XMN_LOAD_SS_STACK(esp + 8));",
                     "    XMN_STORE_SS_STACK(esp + 0xC, xmm0); /* movss */",
                     "    xmm1 = XMN_ADD_SS(xmm1, XMN_LOAD_SS_STACK(esp + 8));",
                     "    MEM32_STACK(esp + 8) = eax;",
                     "    xmm1 = XMN_ADD_SS(xmm1, XMN_LOAD_SS_STACK(esp + 8));"]) == [2]


def test_operands_on_paths_that_meet_are_one():
    body = ["    if (CMP_EQ(_fa, _fb)) goto loc_00010010;",
            "    xmm0 = XMN_MUL_SS(xmm0, XMN_LOAD_SS(esi + 4));",
            "loc_00010010: ;",
            "    xmm1 = XMN_MUL_SS(xmm1, XMN_LOAD_SS(esi + 4));",
            "    XMN_STORE_SS(edi, xmm1); /* movss */",
            "    xmm1 = XMN_SUB_SS(xmm1, XMN_LOAD_SS(esi + 4));"]
    assert operands(body) == [3]
    assert operands(body, sf.ONCE) == [3, 5]
    assert operands(body, sf.NONE) == [1, 3, 5]


def test_operand_in_each_arm_of_a_branch_is_one():
    # the compiler would move the load in front of the branch
    assert operands(["    if (CMP_EQ(_fa, _fb)) goto loc_00010010;",
                     "    xmm0 = XMN_ADD_SS(xmm0, XMN_LOAD_SS(eax + 8));",
                     "    goto loc_00010020;",
                     "loc_00010010: ;",
                     "    xmm1 = XMN_ADD_SS(xmm1, XMN_LOAD_SS(eax + 8));",
                     "loc_00010020: ;"]) == [4]
    assert operands(["    if (CMP_EQ(_fa, _fb)) goto loc_00010010;",
                     "    eax = MEM32(esi);",
                     "    xmm0 = XMN_ADD_SS(xmm0, XMN_LOAD_SS(eax + 8));",
                     "    goto loc_00010020;",
                     "loc_00010010: ;",
                     "    xmm1 = XMN_ADD_SS(xmm1, XMN_LOAD_SS(eax + 8));",
                     "loc_00010020: ;"]) == []


def test_operand_of_a_loop_that_changes_nothing_stays_a_load():
    loop = ["loc_00010010: ;",
            "    xmm0 = XMN_ADD_SS(xmm0, XMN_LOAD_SS(eax + 8));",
            "    %s",
            "    if (CMP_NE(_fa, _fb)) goto loc_00010010;"]
    assert operands([line.replace("%s", "ecx = ecx + 1;") for line in loop]) == [1]
    assert operands([line.replace("%s", "eax = eax + 4;") for line in loop]) == []
    assert operands([line.replace("%s", "XMN_STORE_SS(ecx, xmm0); /* movss */") for line in loop]) == []


def test_operand_of_the_jump_that_closes_a_loop_is_followed_too():
    back = ("    if (XMN_FCMP_GT(XMN_FCMP_REG(xmm0), XMN_FCMP_OP(%s))) { { RECOMP_REGS_STORE(); "
            "RECOMP_BACK_EDGE(0x00010010u); RECOMP_REGS_LOAD(); } goto loc_00010010; } /* ja */")
    def run(addr, step):
        f, body = analysed(["loc_00010010: ;", "    " + step, back % addr, LEAVE])
        return sorted(i - 1 for i in sf.merged_operands(f, body))
    assert run("esi + 4", "XMN_STORE_SS(ecx, xmm0); /* movss */") == []
    assert run("esi + 4", "ecx = ecx + 1;") == [2]


def test_unfold_gives_the_loads_back():
    assert sf.unfold("    xmm1 = XMN_SUB_SS(xmm1, XMN_MEM_SS_STACK(esp + 8)); /* subss */") \
        == "    xmm1 = XMN_SUB_SS(xmm1, XMN_LOAD_SS_STACK(esp + 8)); /* subss */"
    assert sf.unfold("    if (XMN_FCMP_GT(XMN_FCMP_REG(xmm0), XMN_FCMP_OP(eax))) goto loc_00010010;") \
        == "    if (XMN_FCMP_GT(XMN_FCMP_REG(xmm0), XMN_FCMP_MEM(eax))) goto loc_00010010;"


def live_forms(body, readonly=(), leave=0):
    f, body = analysed(body, leave)
    return sf.rewrite_live(body, f.line_liveness(), set(sf.FORMS), readonly)


def test_float_only_carried_from_memory_to_memory_moves_as_an_integer():
    lines, copies, low = live_forms([
        "    xmm0 = XMN_LOAD_SS(eax + 4); /* movss */",
        "    ecx = ecx + 1;",
        "    XMN_STORE_SS_STACK(esp + 8, xmm0); /* movss */",
        "    XMN_STORE_SS(edx, xmm0); /* movss */",
        "    xmm0 = XMN_LOAD_SS_STACK(esp + 0x10); /* movss */",
        "    XMN_STORE_SS(edx + 4, xmm0); /* movss */",
        "    xmm1 = XMN_MUL_SS(xmm1, xmm0); /* mulss */",
        "    XMN_STORE_SS(edx + 8, xmm1); /* movss */", LEAVE])
    assert (copies, low) == (1, 0)
    assert lines[0] == "    RECOMP_MEMBASE_DECL; XMN_COPY_DECL(0);"
    assert lines[1] == "    XMN_COPY_LOAD(0, eax + 4); /* movss */"
    assert lines[3] == "    XMN_COPY_STORE_STACK(esp + 8, 0); /* movss */"
    assert lines[4] == "    XMN_COPY_STORE(edx, 0); /* movss */"
    # the second value is multiplied afterwards: it stays in the register
    assert lines[5] == "    xmm0 = XMN_LOAD_SS_STACK(esp + 0x10); /* movss */"
    assert lines[6] == "    XMN_STORE_SS(edx + 4, xmm0); /* movss */"


def test_copy_needs_the_register_dead_on_every_path():
    body = ["    xmm0 = XMN_LOAD_SS(eax); /* movss */",
            "    XMN_STORE_SS(edx, xmm0); /* movss */",
            "    if (CMP_EQ(_fa, _fb)) goto loc_00010010;",
            "    xmm0 = XMN_ZERO();",
            "loc_00010010: ;",
            "    XMN_STORE_SS(edx + 4, xmm0); /* movss */", LEAVE]
    assert live_forms(body)[1:] == (0, 0)
    # a caller that reads the register after the return keeps it too
    body = ["    xmm0 = XMN_LOAD_SS(eax); /* movss */", "    XMN_STORE_SS(edx, xmm0); /* movss */", LEAVE]
    assert live_forms(body)[1:] == (1, 0)
    assert live_forms(body, leave=rl.BIT["xmm0"])[1:] == (0, 0)
    assert live_forms(body, leave=rl.HIGH["xmm0"])[1:] == (0, 0)


def test_constant_of_a_read_only_section_loads_with_movlps():
    readonly = [(0x1000, 0x2000)]
    body = ["    xmm0 = XMN_LOAD_SS(0x1FF8); /* movss */",
            "    xmm0 = XMN_MUL_SS(xmm0, xmm1); /* mulss */",
            "    XMN_STORE_SS(edx, xmm0); /* movss */",
            "    xmm2 = XMN_LOAD_SS(0x1FFC); /* movss */",     # eight bytes would leave the section
            "    xmm2 = XMN_MUL_SS(xmm2, xmm1); /* mulss */",
            "    xmm3 = XMN_LOAD_SS(0x3000); /* movss */",     # writable
            "    xmm3 = XMN_MUL_SS(xmm3, xmm1); /* mulss */",
            "    xmm4 = XMN_LOAD_SS(eax); /* movss */",        # not a constant
            "    xmm4 = XMN_MUL_SS(xmm4, xmm1); /* mulss */", LEAVE]
    lines, copies, low = live_forms(body, readonly)
    assert (copies, low) == (0, 1)
    assert lines[1] == "    xmm0 = XMN_LOAD_SS_RO(0, 0x1FF8); /* movss */"
    assert lines[2:] == body[1:]


def test_movlps_needs_the_upper_floats_dead():
    readonly = [(0x1000, 0x2000)]
    # MOVSS clears the three upper floats and the packed store writes them
    body = ["    xmm0 = XMN_LOAD_SS(0x1000); /* movss */", "    XMN_STORE(edx, xmm0); /* movaps */", LEAVE]
    assert live_forms(body, readonly)[1:] == (0, 0)
    body = ["    xmm0 = XMN_LOAD_SS(0x1000); /* movss */", "    XMN_STORE_SS(edx, xmm0); /* movss */",
            "    xmm0 = XMN_MUL_SS(xmm0, xmm1);", LEAVE]
    assert live_forms(body, readonly)[1:] == (0, 1)
    assert live_forms(body, readonly, leave=rl.HIGH["xmm0"])[1:] == (0, 0)


def test_register_liveness_reads_the_new_forms_as_the_old():
    old = ["    xmm0 = XMN_LOAD_SS(0x1000); /* movss */",
           "    xmm1 = XMN_LOAD_SS(eax); /* movss */",
           "    XMN_STORE_SS(edx, xmm1); /* movss */",
           "    xmm0 = XMN_MUL_SS(xmm0, XMN_LOAD_SS(esi + 4)); /* mulss */",
           "    _fca = XMN_GET(xmm0); _fcb = MEMF(ecx); /* comiss */",
           "    if ((_fca > _fcb)) goto loc_00010010; /* ja */",
           "    XMN_STORE_SS(edx + 4, xmm0); /* movss */",
           "loc_00010010: ;", LEAVE]
    f, body = analysed([DECL] + old)
    new, _, _ = sf.rewrite_local(body, set(sf.FORMS))
    new, copies, low = sf.rewrite_live(new, f.line_liveness(), set(sf.FORMS), [(0x1000, 0x2000)])
    assert (copies, low) == (1, 1) and "XMN_FCMP_OP(ecx)" in new[7] and "XMN_MEM_SS(esi + 4)" in new[5]
    g = rl.Function("sub_00010000", new, True)
    rl.Tree({g.name: g}, set(), set()).solve()
    assert g.live[0] == f.live[0]       # the general registers read, no SSE register
    assert not g.live[0] >> len(rl.GPR)


def test_whole_tree_holds_back_named_functions_and_left_out_forms():
    function = ["void sub_00010000(void)", "{", "    RECOMP_MEMBASE_DECL;",
                "    xmm0 = XMN_MUL_SS(xmm0, XMN_LOAD_SS(esi + 4)); /* mulss */", LEAVE, "}"]
    texts = {"recomp_0000.c": list(function)}
    stats = sf.rewrite_tree(texts, set(sf.FORMS))
    assert stats["mem"] == 1 and "XMN_MEM_SS(esi + 4)" in texts["recomp_0000.c"][3]
    texts = {"recomp_0000.c": list(function)}
    stats = sf.rewrite_tree(texts, set(sf.FORMS), fallback={"sub_00010000": sf.NONE})
    assert stats["unfolded"] == 1 and texts["recomp_0000.c"] == function
    texts = {"recomp_0000.c": list(function)}
    assert sf.rewrite_tree(texts, {"comiss"})["mem"] == 0 and texts["recomp_0000.c"] == function


LISTING = """
_sub_00010000 PROC
\tmovups\txmm0, XMMWORD PTR _g_xmm2[ebx]
  00276\t0f 10 81 00 00
\t01 10\t\t movups\t xmm0, XMMWORD PTR [ecx+268500992]
\tsubss\txmm1, xmm0
\tmovups\tXMMWORD PTR [ecx+268500992], xmm0
_sub_00010000 ENDP
_sub_00010020 PROC
\tmulss\txmm1, XMMWORD PTR [ecx+268500992]
_sub_00010020 ENDP
"""


def test_fold_check_counts_loads_from_guest_memory_and_steps_the_level():
    on = fc.loads(LISTING)
    assert on == {"sub_00010000": 1, "sub_00010020": 0}
    off = {"sub_00010000": 0, "sub_00010020": 0}
    assert fc.decide(on, off, {}) == ({"sub_00010000": fc.ONCE}, ["sub_00010000"])
    assert fc.decide(on, off, {"sub_00010000": fc.ONCE}) == ({"sub_00010000": fc.NONE}, ["sub_00010000"])
    assert fc.decide(on, off, {"sub_00010000": fc.NONE}) == ({"sub_00010000": fc.NONE}, [])
    assert fc.decide(off, off, {"sub_00010020": fc.ONCE}) == ({"sub_00010020": fc.ONCE}, [])


# ---- the forms against the code they replace, compiled ----

BODY = [
    "    uint32_t r_eax = 0x200, r_ecx = 0, r_edx = 0x300, r_esi = 0x100, r_esp = 0x800;",
    "    __m128 r_xmm0 = _mm_setzero_ps(), r_xmm1 = _mm_setzero_ps(), r_xmm2 = _mm_setzero_ps();",
    "    uint32_t _r = 0;",
    DECL,
    "    (void)_fca; (void)_fcb;",
    "    xmm0 = XMN_LOAD_SS(esi); /* movss */",
    "    xmm0 = XMN_MUL_SS(xmm0, XMN_LOAD_SS(esi + 4)); /* mulss */",
    "    xmm0 = XMN_SUB_SS(xmm0, XMN_LOAD_SS(esi + 4)); /* subss */",
    "    xmm0 = XMN_ADD_SS(xmm0, XMN_LOAD_SS_STACK(esp + 8)); /* addss */",
    "    xmm0 = XMN_DIV_SS(xmm0, XMN_LOAD_SS(0x1F0)); /* divss */",
    "    XMN_STORE_SS(esi + 0x20, xmm0); /* movss */",
    "    xmm1 = XMN_LOAD_SS(esi + 8); /* movss */",
    "    XMN_STORE_SS(esi + 0x24, xmm1); /* movss */",
    "    XMN_STORE_SS_STACK(esp + 0x10, xmm1); /* movss */",
    "    xmm1 = XMN_LOAD_SS(0x1F4); /* movss */",
    "    xmm1 = XMN_MUL_SS(xmm1, xmm0); /* mulss */",
    "    XMN_STORE_SS(esi + 0x28, xmm1); /* movss */",
    "    xmm2 = XMN_LOAD_SS_STACK(esp + 8); /* movss */",
    "    XMN_STORE_SS(esi + 0x2C, xmm2); /* movss */",
    "    _fca = XMN_GET(xmm0); _fcb = MEMF(esi + 0xC); /* comiss */",
    "    if ((_fca > _fcb)) goto loc_00010010; /* ja */",
    "    _r |= 1;",
    "",
    "loc_00010010: ;",
    "    _fca = XMN_GET(xmm0); _fcb = XMN_GET(xmm1); /* comiss */",
    "    if (!(_fca >= _fcb)) goto loc_00010020; /* jb */",
    "    _r |= 2;",
    "",
    "loc_00010020: ;",
    "    _fca = XMN_GET(xmm1); _fcb = MEMF_STACK(esp + 8); /* ucomiss */",
    "    _r |= (((_fca == _fcb || (_fca != _fca || _fcb != _fcb))) ? 0x40u : 0u) | "
    "(((_fca != _fca || _fcb != _fcb)) ? 0x04u : 0u) | ((!(_fca >= _fcb)) ? 0x100u : 0u);",
    "    if (!(_fca > _fcb)) goto loc_00010030; /* jbe */",
    "    _r |= 0x1000;",
    "",
    "loc_00010030: ;",
    "    _fca = XMN_GET(xmm0); _fcb = MEMF(esi + 0xC); /* comiss */",
    "    if (!(_fca >= _fcb)) goto loc_00010040; /* jb */",
    "    _r |= 0x2000;",
    "",
    "loc_00010040: ;",
    "    g_result = _r;",
    LEAVE,
]

PROGRAM = r"""
#define RECOMP_GENERATED_CODE
#define RECOMP_HOST_SSE
#define RECOMP_REG_CACHE
#include <stdio.h>
#include <string.h>
#include "recomp_types.h"

ptrdiff_t g_xbox_mem_offset;
static uint32_t g_result;
static __m128 g_guest_aligned[0x100];
#define RECOMP_REGS_STORE() ((void)0)

static void run(void)
{
%(body)s
}

static const uint32_t bits[] = { 0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u,
    0x7FC00000u, 0xFFC12345u, 0x7FA00000u, 0x00000001u, 0x807FFFFFu, 0x40490FDBu, 0x3F7FFFFFu, 0x7F7FFFFFu };
#define N (sizeof bits / sizeof bits[0])

int main(void)
{
    uint8_t *const m = (uint8_t *)g_guest_aligned;
    uint64_t h = 14695981039346656037ull;
    unsigned i, j, k, q, cases = 0;
    g_xbox_mem_offset = (ptrdiff_t)m;
    for (i = 0; i < N; i++) for (j = 0; j < N; j++) for (k = 0; k < N; k++) {
        const uint32_t v[7] = { bits[i], bits[j], bits[k], bits[(i + j) %% N], bits[(j + k) %% N],
                                bits[(i + 2 * k) %% N], bits[(3 * i + j + k) %% N] };
        memset(m, 0xA5, sizeof g_guest_aligned);
        memcpy(m + 0x100, &v[0], 4); memcpy(m + 0x104, &v[1], 4); memcpy(m + 0x108, &v[2], 4);
        memcpy(m + 0x10C, &v[3], 4); memcpy(m + 0x808, &v[4], 4); memcpy(m + 0x1F0, &v[5], 4);
        memcpy(m + 0x1F4, &v[6], 4);
        run();
        h = (h ^ g_result) * 1099511628211ull;
        for (q = 0; q < sizeof g_guest_aligned; q++)
            h = (h ^ m[q]) * 1099511628211ull;
        cases++;
    }
    printf("%%u %%08x%%08x\n", cases, (unsigned)(h >> 32), (unsigned)h);
    return 0;
}
"""


def _run(tmp_path, name, body, defines=()):
    cc = c_fixture.compiler()
    source, exe = tmp_path / (name + ".c"), tmp_path / (name + ".exe")
    source.write_text(PROGRAM % {"body": "\n".join(body)}, encoding="utf-8")
    include = ROOT / "templates" / "runtime"
    if c_fixture.is_msvc(cc):
        cmd = [cc, "/nologo", "/O2", "/W0", "/arch:SSE", "/I" + str(include)] + ["/D" + d for d in defines] \
            + [str(source), "/Fe:" + str(exe), "/Fo:" + str(tmp_path) + "\\"]
    else:
        cmd = [cc, "-w", "-O2", "-msse", "-I", str(include)] + ["-D" + d for d in defines] + [str(source), "-o", str(exe)]
    built = subprocess.run(cmd, cwd=tmp_path, capture_output=True, text=True)
    assert built.returncode == 0, built.stdout + built.stderr
    ran = subprocess.run([str(exe)], capture_output=True, text=True)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    return ran.stdout.strip()


def test_every_form_gives_the_bits_of_the_code_it_replaces(tmp_path):
    if platform.machine().lower() not in ("x86", "i386", "i686", "amd64", "x86_64"):
        pytest.skip("SSE intrinsics need an x86 host")
    if not c_fixture.compiler():
        pytest.skip("C compiler unavailable")
    f, body = analysed(BODY)
    new, compares, operands = sf.rewrite_local(body, set(sf.FORMS))
    merged = sf.merged_operands(f, new)
    new = [sf.unfold(line) if i in merged else line for i, line in enumerate(new)]
    new, copies, low = sf.rewrite_live(new, f.line_liveness(), set(sf.FORMS), [(0x1F0, 0x200)])
    text = "\n".join(new)
    assert (compares, operands, len(merged), copies, low) == (4, 4, 2, 2, 1)
    assert "XMN_SUB_SS(xmm0, XMN_LOAD_SS(esi + 4))" in text         # the address MULSS read just before
    assert "XMN_FCMP_GE(XMN_FCMP_REG(xmm0), XMN_FCMP_MEM(esi + 0xC))" in text
    assert "XMN_LOAD_SS_RO(1, 0x1F4)" in text and "XMN_COPY_LOAD_STACK(2, esp + 8)" in text
    want = _run(tmp_path, "old", body)
    assert want.split()[0] == "2744"
    assert _run(tmp_path, "new", new) == want
    switches = ("RECOMP_SSE_MEM_OPERAND", "RECOMP_SSE_COMISS", "RECOMP_SSE_INT_COPY", "RECOMP_SSE_LOW_LOAD")
    assert _run(tmp_path, "off", new, [s + "=0" for s in switches]) == want
    for s in switches:
        assert _run(tmp_path, "but_" + s[11:].lower(), new, [s + "=0"]) == want
