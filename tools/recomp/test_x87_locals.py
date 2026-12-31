"""x87_locals: the x87 stack on C locals inside a run of code."""

import re

import pytest

from tools.recomp import reg_liveness, x87_locals

HEAD = ["void sub_00010000(void)", "{", "    uint32_t r_eax = g_eax, r_esp = g_esp;"]


def rewrite(*body, leaves=None, suffix=""):
    out, _ = x87_locals.rewrite_function(HEAD + list(body) + ["}"], leaves, suffix)
    return [line.strip() for line in out[3:-1] if line.strip()]


def test_expression_needs_no_stack():
    out = rewrite("    fp_push(MEMF(eax)); /* fld */",
                  "    fp_top() = RECOMP_FP_PC(fp_top() * MEMF(eax + 4)); /* fmul */",
                  "    MEMF(eax + 8) = (float)fp_top(); fp_pop(); /* fstp */")
    assert out == ["uint32_t r_eax = g_eax, r_esp = g_esp;",
                   "_st0 = MEMF(eax); /* fld */",
                   "_st0 = RECOMP_FP_PC(_st0 * MEMF(eax + 4)); /* fmul */",
                   "MEMF(eax + 8) = (float)_st0; /* fstp */"]


def test_value_left_for_a_call_is_stored():
    out = rewrite("    fp_push(1.0); /* fld1 */",
                  "    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); "
                  "RECOMP_ABI_CALL(0x00020000u, sub_00020000); RECOMP_REGS_LOAD(); }",
                  "    MEMF(eax) = (float)fp_top(); fp_pop(); /* fstp */")
    assert out[2] == ("g_fp_stack[(g_fp_top + 7u) & 7u] = _st0; "
                      "g_fp_top = (g_fp_top + 7u) & 7u;")
    assert out[4] == ("_st0 = g_fp_stack[(g_fp_top + 0u) & 7u]; "
                      "MEMF(eax) = (float)_st0; /* fstp */")
    assert out[5] == "g_fp_top = (g_fp_top + 1u) & 7u;"


def test_conditional_jump_stores_on_its_own_path():
    out = rewrite("    fp_push(MEMF(eax));",
                  "    if (CMP_EQ(_fa, _fb)) goto loc_00010020; /* je */",
                  "loc_00010010: ;",
                  "    MEMF(eax) = (float)fp_top(); fp_pop(); /* fstp */",
                  "loc_00010020: ;")
    assert out[2].startswith("if (CMP_EQ(_fa, _fb)) { g_fp_stack[")
    assert out[2].endswith("goto loc_00010020; } /* je */")
    # nothing jumps to loc_00010010: the value is still in its local there
    assert out[4] == "MEMF(eax) = (float)_st0; /* fstp */"
    assert out[5] == "loc_00010020: ;"


def test_switch_stores_before_it():
    out = rewrite("    fp_push(MEMF(eax));", "    switch (ecx) {",
                  "    case 0u: goto loc_00010010;", "    default: break; }",
                  "loc_00010010: ;", "    fp_pop();")
    assert out[2].startswith("g_fp_stack[") and out[3] == "switch (ecx) {"
    assert out[4].startswith("case 0u")


def test_exchange_and_duplicate():
    out = rewrite("    fp_push(MEMF(eax));",
                  "    { double _t = fp_top(); fp_push(_t); } /* fld st(0) */",
                  "    fp_top() = fabs(fp_top()); /* fabs */",
                  "    { double _t = fp_top(); fp_top() = fp_st1(); fp_st1() = _t; } /* fxch */",
                  "    MEMF(eax) = (float)fp_top(); fp_pop(); /* fstp */",
                  "    MEMF(eax + 4) = (float)fp_top(); fp_pop(); /* fstp */")
    assert out[2:] == ["_st1 = _st0; /* fld st(0) */", "_st1 = fabs(_st1); /* fabs */",
                       "/* fxch */", "MEMF(eax) = (float)_st0; /* fstp */",
                       "MEMF(eax + 4) = (float)_st1; /* fstp */"]


def test_status_word_reports_the_real_top():
    out = rewrite("    fp_push(MEMF(eax));",
                  "    eax = (uint32_t)(uint16_t)(((g_fp_top & 7u) << 11) | g_fp_cc); /* fnstsw */",
                  "    fp_pop();")
    assert "(((g_fp_top + 7u) & 7u) << 11)" in out[2]


def test_unknown_statement_keeps_the_memory_form():
    line = "    if (recomp_fp_trig_in_range(fp_top())) { double _c; " \
           "fp_top() = recomp_x87_sincos(fp_top(), &_c); fp_push(_c); }"
    out = rewrite("    fp_push(MEMF(eax));", line)
    assert out[-1] == line.strip()
    assert out[-2].startswith("g_fp_stack[")


@pytest.mark.parametrize("line", ["recomp_fnsave(eax, 0);", "recomp_frstor(eax, 0);",
                                  "recomp_fxsave(eax);", "recomp_fxrstor(eax);"])
def test_helpers_that_use_the_whole_stack_see_it(line):
    out = rewrite("    fp_push(MEMF(eax));", "    " + line,
                  "    MEMF(eax) = (float)fp_top(); fp_pop();")
    k = out.index(line)
    assert out[k - 1].startswith("g_fp_stack[")
    # and what comes after it reads the stack again
    assert out[k + 1].startswith("_st0 = g_fp_stack[")


def test_leaf_call_is_inlined():
    leaves = x87_locals.read_leaves(
        "/* RECOMP_LEAF 00020000 (stack:float stack:double) -> fp */\n"
        "/* RECOMP_LEAF 00030000 (st0) -> edx:eax */\n")
    call = "    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); " \
           "RECOMP_ABI_CALL(0x%su, sub_%s); RECOMP_REGS_LOAD(); } /* call */"
    out = rewrite(call % ("00020000", "00020000"), call % ("00030000", "00030000"),
                  leaves=leaves, suffix="_STACK")
    assert out[1] == "_st0 = recomp_leaf_00020000(MEMF_STACK(esp), MEMD_STACK(esp + 4)); /* call */"
    # eax is a local of the function, edx is not: its global
    assert out[2] == ("{ uint64_t _v = (uint64_t)recomp_leaf_00030000(_st0); "
                      "eax = (uint32_t)_v; g_edx = (uint32_t)(_v >> 32); } /* call */")


def _convert(*regs):
    """A function that names regs and returns what an edx:eax leaf gave."""
    names = "".join("r_%s = g_%s, " % (r, r) for r in regs)
    lines = ["void sub_00010000(void)", "{", "    uint32_t %sr_esp = g_esp;" % names,
             "    fp_push(MEMF_STACK(esp + 4)); /* fld */",
             "    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); "
             "RECOMP_ABI_CALL(0x00030000u, sub_00030000); RECOMP_REGS_LOAD(); } /* call */",
             "    esp += 4; { RECOMP_REGS_STORE(); return; } /* ret */", "}"]
    leaves = x87_locals.read_leaves("/* RECOMP_LEAF 00030000 (st0) -> edx:eax */")
    out, changed = x87_locals.rewrite_function(lines, leaves)
    assert changed
    return out


@pytest.mark.parametrize("regs, eax, edx", [
    (("eax",), "eax", "g_edx"), (("edx",), "g_eax", "edx"),
    (("eax", "edx"), "eax", "edx"), ((), "g_eax", "g_edx")])
def test_leaf_result_in_two_registers_is_never_lost(regs, eax, edx):
    line = next(x for x in _convert(*regs) if "recomp_leaf_" in x)
    assert "{ uint64_t _v = (uint64_t)recomp_leaf_00030000(_st0); " \
           "%s = (uint32_t)_v; %s = (uint32_t)(_v >> 32); }" % (eax, edx) in line


@pytest.mark.parametrize("regs", [("eax",), ("edx",), ("eax", "edx"), ()])
@pytest.mark.parametrize("value", [-3, 7, -(1 << 40), (1 << 31) + 5])
def test_leaf_result_keeps_its_sign_and_high_half(regs, value):
    """The generated assignments, carried out on a 64-bit two's complement value."""
    line = next(x for x in _convert(*regs) if "recomp_leaf_" in x)
    v, got = value & (1 << 64) - 1, {}
    for reg, high in re.findall(r"\b(?:g_)?(e[ad]x) = \(uint32_t\)(\(_v >> 32\)|_v);", line):
        got[reg] = v >> 32 if high != "_v" else v & 0xFFFFFFFF
    assert (got["edx"] << 32 | got["eax"]) == v


def test_caller_reads_a_leaf_result_its_callee_never_names():
    """After reg_liveness the caller still loads eax, and stores no stale one."""
    call = "    PUSH32(esp, 0x00020005u); { RECOMP_REGS_STORE(); " \
           "RECOMP_ABI_CALL(0x00010000u, sub_00010000); RECOMP_REGS_LOAD(); }"
    lines = {"sub_00010000": _convert()[2:-1],
             "sub_00020000": ["    uint32_t r_eax = g_eax, r_ecx = g_ecx, r_esp = g_esp;",
                              call, "    PUSH32(esp, eax); /* push */",
                              "    esp += 4; { RECOMP_REGS_STORE(); return; } /* ret */"]}
    fs = {n: reg_liveness.Function(n, b, True) for n, b in lines.items()}
    tree = reg_liveness.Tree(fs, set(), set())
    tree.solve()
    out = {n: "\n".join(reg_liveness.rewrite(f, lines[n], tree, [0, 0])) for n, f in fs.items()}
    after = out["sub_00020000"].split("sub_00010000);")[1].split("}")[0]
    assert "r_eax = g_eax" in after and "r_ecx = g_ecx" not in after
    assert "g_eax = (uint32_t)_v;" in out["sub_00010000"]
    assert "g_eax = r_eax" not in out["sub_00010000"]


def test_chunk_is_rewritten_once():
    chunk = "\n".join(["#define RECOMP_REG_CACHE", '#include "recomp_funcs.h"', ""] + HEAD
                      + ["    fp_push(1.0);", "    fp_pop();", "}", ""])
    once, count = x87_locals.rewrite_chunk(chunk)
    assert count == 1 and x87_locals.MARK in once
    assert x87_locals.rewrite_chunk(once) == (once, 0)


def test_leaf_with_popped_arguments_and_set_registers():
    leaves = x87_locals.read_leaves(
        "/* RECOMP_LEAF 00040000 (stack:u32 stack:u32) -> eax ret 8 sets ecx edx dead xmm0 */\n"
        "/* RECOMP_LEAF 00050000 (stack:u32) -> fp ret 4 sets edx xmm1 */\n"
        "/* RECOMP_LEAF 00060000 (stack:u32 stack:float) -> none */\n")
    assert leaves["00040000"] == (["stack:u32", "stack:u32"], "eax", 8, ["ecx", "edx"])
    call = "    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); " \
           "RECOMP_ABI_CALL(0x%su, sub_%s); RECOMP_REGS_LOAD(); }"
    out = rewrite(call % ("00040000", "00040000"), call % ("00050000", "00050000"),
                  call % ("00060000", "00060000"), leaves=leaves, suffix="_STACK")
    # eax is a local of the function, ecx and edx are not: their globals
    assert out[1] == ("eax = recomp_leaf_00040000(&g_ecx, &g_edx, MEM32_STACK(esp), "
                      "MEM32_STACK(esp + 4)); esp += 8;")
    # an SSE register the function does not name goes through a copy of its global
    assert out[2] == ("{ __m128 _xmm1 = XMN_FROM_GLOBAL(g_xmm1); _st0 = recomp_leaf_00050000("
                      "&g_edx, &_xmm1, MEM32_STACK(esp)); XMN_TO_GLOBAL(g_xmm1, _xmm1); "
                      "esp += 4; }")
    assert out[3] == "recomp_leaf_00060000(MEM32_STACK(esp), MEMF_STACK(esp + 4));"


def test_leaf_setting_sse_registers_needs_host_sse():
    leaves = x87_locals.read_leaves("/* RECOMP_LEAF 00050000 (stack:u32) -> fp ret 4 sets xmm1 */")
    line = "    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); " \
           "RECOMP_ABI_CALL(0x00050000u, sub_00050000); RECOMP_REGS_LOAD(); }"
    assert rewrite(line, leaves=leaves) == [line.strip()]


def test_leaf_registers_the_function_names_are_its_locals():
    head = ["void sub_00010000(void)", "{",
            "    uint32_t r_eax = g_eax, r_ecx = g_ecx, r_esp = g_esp;",
            "    __m128 r_xmm1 = XMN_FROM_GLOBAL(g_xmm1);"]
    leaves = x87_locals.read_leaves(
        "/* RECOMP_LEAF 00040000 (stack:u32) -> eax ret 4 sets ecx xmm1 */")
    line = "    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); " \
           "RECOMP_ABI_CALL(0x00040000u, sub_00040000); RECOMP_REGS_LOAD(); }"
    out, changed = x87_locals.rewrite_function(head + [line, "}"], leaves, "_STACK")
    assert changed
    assert out[4].strip() == ("eax = recomp_leaf_00040000(&ecx, &xmm1, MEM32_STACK(esp)); "
                              "esp += 4;")


def test_leaf_gets_the_stack_pointer():
    leaves = x87_locals.read_leaves("/* RECOMP_LEAF 00070000 (esp stack:u32) -> fp sets edx */")
    line = "    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); " \
           "RECOMP_ABI_CALL(0x00070000u, sub_00070000); RECOMP_REGS_LOAD(); }"
    assert rewrite(line, leaves=leaves, suffix="_STACK")[1] == \
        "_st0 = recomp_leaf_00070000(&g_edx, esp, MEM32_STACK(esp));"
