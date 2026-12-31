"""reg_liveness: only the register copies somebody reads stay."""

from tools.recomp import reg_liveness as rl

CALL = ("    PUSH32(esp, 0x00010005u); { RECOMP_REGS_STORE(); "
        "RECOMP_ABI_CALL(0x%su, sub_%s); RECOMP_REGS_LOAD(); } /* call */")
ICALL = ("    { RECOMP_REGS_STORE(); RECOMP_ICALL_SAFE_AT(_t, _e, 0x00010001u); "
         "RECOMP_REGS_LOAD(); }")
RET = "    esp += 4; { RECOMP_REGS_STORE(); return; } /* ret */"


def build(functions, taken=(), by_hand=(), host_sse=True, **kw):
    """{address: body lines} -> {address: rewritten text}"""
    lines = {}
    for addr, body in functions.items():
        regs = sorted({r for r in rl._NAME.findall("\n".join(body)) if not r.startswith("xmm")})
        sse = sorted({r for r in rl._NAME.findall("\n".join(body)) if r.startswith("xmm")})
        lines["sub_" + addr] = (
            ["    uint32_t %s;" % ", ".join("r_%s = g_%s" % (r, r) for r in regs + ["esp"])]
            + [("    __m128 r_%s = XMN_FROM_GLOBAL(g_%s);" if host_sse else
                "    RecompXmm r_%s = g_%s;") % (r, r) for r in sse] + body)
    fs = {n: rl.Function(n, b, True) for n, b in lines.items()}
    tree = rl.Tree(fs, {"sub_" + t for t in taken}, {"sub_" + t for t in by_hand}, **kw)
    tree.solve()
    return {n[4:]: "\n".join(rl.rewrite(f, lines[n], tree, [0, 0])) for n, f in fs.items()}


def test_argument_and_result_are_kept_the_rest_goes():
    out = build({
        "00010000": ["    ecx = 5;", "    edx = 6;", CALL % (("00020000",) * 2),
                     "    MEM32(0x100) = eax;", "    ecx = 1;", "    edx = 1;", RET],
        "00020000": ["    eax = ecx;", "    edx = 0;", RET]})
    call = next(x for x in out["00010000"].split("\n") if "ABI_CALL" in x)
    assert "g_ecx = r_ecx" in call and "g_edx" not in call
    assert "r_eax = g_eax" in call and "r_ecx = g_ecx" not in call
    assert "{ g_eax = r_eax; g_esp = r_esp; return; }" in out["00020000"]
    assert "r_ecx = g_ecx" in out["00020000"] and "r_eax = 0" in out["00020000"]


def test_register_passed_over_a_function_that_does_not_touch_it():
    out = build({
        "00010000": ["    esi = 5;", CALL % (("00020000",) * 2), "    MEM32(0x100) = esi;", RET],
        "00020000": ["    if (CMP_EQ(_fa, _fb)) goto loc_00020009;", "    esi = 7;",
                     "loc_00020009: ;", RET]})
    assert "g_esi = r_esi; g_esp = r_esp; RECOMP_ABI" in out["00010000"]
    assert "r_esi = g_esi" in out["00020000"]
    assert "{ g_esi = r_esi; g_esp = r_esp; return; }" in out["00020000"]


def test_what_one_caller_wants_does_not_reach_another():
    out = build({
        "00010000": ["    esi = 5;", CALL % (("00030000",) * 2), "    MEM32(0x100) = esi;", RET],
        "00020000": ["    esi = 5;", "    MEM32(0x104) = esi;", CALL % (("00030000",) * 2), RET],
        "00030000": ["    ecx = 1;", RET]})
    assert "g_esi = r_esi; g_esp = r_esp; RECOMP_ABI" in out["00010000"]
    assert "g_esi = r_esi; g_esp = r_esp; RECOMP_ABI" not in out["00020000"]


def test_scalar_instruction_does_not_read_its_target():
    out = build({
        "00010000": ["    xmm0 = XMN_ZERO();", CALL % (("00020000",) * 2), RET],
        "00020000": ["    xmm0 = _mm_cvtsi32_ss(xmm0, (int)MEM32(0x100));",
                     "    XMN_STORE_SS(0x104, xmm0);", RET]})
    assert "XMN_TO_GLOBAL" not in out["00010000"]
    packed = build({
        "00010000": ["    xmm0 = XMN_ZERO();", CALL % (("00020000",) * 2), RET],
        "00020000": ["    xmm0 = _mm_cvtsi32_ss(xmm0, (int)MEM32(0x100));",
                     "    XMN_STORE(0x104, xmm0);", RET]})
    assert "XMN_TO_GLOBAL(g_xmm0, r_xmm0); g_esp = r_esp; RECOMP_ABI" in packed["00010000"]


def test_call_through_a_pointer():
    fs = {"00010000": ["    ecx = 1;", "    xmm0 = XMN_ZERO();", ICALL, RET],
          "00020000": ["    XMN_STORE_SS(0x104, xmm0);", RET]}
    assert "XMN_TO_GLOBAL" in build(fs, taken=["00020000"])["00010000"]
    out = build(fs, taken=["00020000"], pointers_pass_sse=False)["00010000"]
    assert "XMN_TO_GLOBAL" not in out and "g_ecx = r_ecx" in out


def test_loop_edge_costs_the_flag_alone():
    out = build({"00010000": [
        "    ecx = 9;", "loc_00010002: ;", "    ecx--;",
        "    if (CMP_NE(_fa, _fb)) { { RECOMP_REGS_STORE(); RECOMP_BACK_EDGE(0x00010007u); "
        "RECOMP_REGS_LOAD(); } goto loc_00010002; } /* jne */", RET]})
    assert ("{ if (RECOMP_BACK_EDGE_PENDING()) { g_ecx = r_ecx; g_esp = r_esp; "
            "xbox_GuestCpuPreempt(0x00010007u); r_ecx = g_ecx; r_esp = g_esp; } "
            "goto loc_00010002; }") in out["00010000"]


def test_return_inside_a_block_may_be_skipped():
    out = build({
        "00010000": ["    esi = 5;", CALL % (("00020000",) * 2), RET],
        "00020000": ["    if (CMP_EQ(_fa, _fb)", "        || CMP_NE(_fa, _fb)) {",
                     "    { RECOMP_REGS_STORE(); return; }", "    }",
                     "    MEM32(0x100) = esi;", RET]})
    assert "g_esi = r_esi; g_esp = r_esp; RECOMP_ABI" in out["00010000"]


def test_call_handed_on_by_a_function_that_names_no_register():
    out = build({
        "00010000": ["    ecx = 5;", CALL % (("00020000",) * 2), "    MEM32(0x100) = eax;", RET],
        "00020000": ["    g_seh_ebp = ebp; sub_00030000(); return; /* tail jmp */"],
        "00030000": ["    eax = ecx;", RET]})
    assert "g_ecx = r_ecx; g_esp = r_esp; RECOMP_ABI" in out["00010000"]
    assert "{ g_eax = r_eax; g_esp = r_esp; return; }" in out["00030000"]


def test_union_register_written_in_part_keeps_the_rest():
    """Without host_sse an SSE register is a union of four floats: a write of
    one lane is no new value, across a call and across a loop edge."""
    body = ["    xmm0 = XMM_LOADU(0x100); /* movups */",
            "    xmm1 = XMM_SCALAR(MEMF(0x110)); /* movss */",
            CALL % (("00020000",) * 2),
            "    xmm0.f[0] = xmm0.f[0] * MEMF(0x120); /* mulss */",
            "loc_00010020: ;",
            "    ecx--;",
            "    if (TEST_NZ(ecx, ecx)) { { RECOMP_REGS_STORE(); RECOMP_BACK_EDGE(0x00010024u); "
            "RECOMP_REGS_LOAD(); } goto loc_00010020; }",
            "    XMM_STOREU(0x130, xmm0); /* movups */", RET]
    out = build({"00010000": body, "00020000": ["    xmm2.f[0] = 1.0f;", "    MEMF(0x140) = xmm2.f[0];", RET]},
                host_sse=False)
    call = next(x for x in out["00010000"].split("\n") if "ABI_CALL" in x)
    edge = next(x for x in out["00010000"].split("\n") if "xbox_GuestCpuPreempt" in x)
    for line in (call, edge):
        assert "g_xmm0 = r_xmm0" in line and "r_xmm0 = g_xmm0" in line
        assert "xmm1" not in line and "XMN_" not in line
    # a lane written first still reads the register: its entry copy stays
    assert "RecompXmm r_xmm2 = g_xmm2;" in out["00020000"]
    assert "g_xmm2 = r_xmm2" not in out["00020000"]
