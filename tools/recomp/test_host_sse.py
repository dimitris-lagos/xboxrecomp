"""host_sse: the guest's XMM registers as __m128."""

from tools.recomp.host_sse import MARK, rewrite_chunk, rewrite_function, rewrite_line


def test_scalar_load_store_and_arithmetic():
    assert rewrite_line("    xmm0 = XMM_SCALAR(MEMF(eax + 4)); /* movss */") \
        == "    xmm0 = XMN_LOAD_SS(eax + 4); /* movss */"
    assert rewrite_line("    MEMF(eax) = xmm1.f[0]; /* movss */") \
        == "    XMN_STORE_SS(eax, xmm1); /* movss */"
    assert rewrite_line("    xmm0.f[0] = xmm0.f[0] * xmm1.f[0]; /* mulss */") \
        == "    xmm0 = XMN_MUL_SS(xmm0, xmm1); /* mulss */"
    assert rewrite_line("    xmm0.f[0] = xmm0.f[0] - MEMF(ecx); /* subss */") \
        == "    xmm0 = XMN_SUB_SS(xmm0, XMN_LOAD_SS(ecx)); /* subss */"


def test_packed_and_unaligned():
    assert rewrite_line("    xmm2 = XMM_MUL(xmm2, XMM_MEM(ecx)); /* mulps */") \
        == "    xmm2 = XMN_MUL(xmm2, XMN_LOAD(ecx)); /* mulps */"
    assert rewrite_line("    xmm2 = XMM_MEM(ecx); /* movups */") \
        == "    xmm2 = XMN_LOADU(ecx); /* movups */"


def function(*body):
    return ["void sub_00010000(void)", "{", "    RECOMP_MEMBASE_DECL;"] + list(body) + ["}"]


def test_compare_keeps_unordered():
    lines, done = rewrite_function(function(
        "    double _fca = 0.0, _fcb = 0.0;",
        "    _fca = xmm0.f[0]; _fcb = MEMF(eax); /* comiss */",
        "    if ((_fca <= _fcb || (_fca != _fca || _fcb != _fcb))) goto loc_00010010;"))
    assert done
    text = "\n".join(lines)
    assert "float _fca = 0.0f" in text
    assert "if (!(_fca > _fcb)) goto loc_00010010;" in text


def test_stack_accesses_skip_the_fold():
    lines, _ = rewrite_function(function(
        "    xmm0 = XMM_SCALAR(MEMF(esp + 8)); /* movss */",
        "    eax = MEM32(esp);", "    ecx = MEM32(eax);"))
    assert lines[3:6] == ["    xmm0 = XMN_LOAD_SS_STACK(esp + 8); /* movss */",
                          "    eax = MEM32_STACK(esp);", "    ecx = MEM32(eax);"]


def test_low_and_high_halves_become_one_load():
    lines, _ = rewrite_function(function(
        "    XMM_LOAD_LOW(xmm0, ebx + ecx * 8); /* movlps */",
        "    XMM_LOAD_HIGH(xmm0, ebx + ecx * 8 + 8); /* movhps */",
        "    XMM_LOAD_LOW(xmm2, ebx + 0x10); /* movlps */",
        "    XMM_LOAD_HIGH(xmm2, ebx + 0x18); /* movhps */",
        "    XMM_LOAD_LOW(xmm3, eax); /* movlps */",
        "    XMM_LOAD_HIGH(xmm3, ecx + 8); /* movhps */"))
    assert lines[3:7] == [
        "    xmm0 = XMN_LOADU(ebx + ecx * 8); /* movlps + movhps */",
        "    xmm2 = XMN_LOADU(ebx + 0x10); /* movlps + movhps */",
        "    XMN_LOAD_HIGH(xmm3, ecx + 8); /* movhps */",
        "    XMN_LOAD_LOW(xmm3, eax); /* movlps */"]


def test_function_on_the_globals_is_left_alone():
    chunk = "\n".join(["#define RECOMP_REG_CACHE", "#define esp g_esp"]
                      + function("    xmm0 = XMM_SCALAR(MEMF(eax)); /* movss */")
                      + ["#define esp r_esp"]
                      + function("    xmm0 = XMM_SCALAR(MEMF(eax)); /* movss */"))
    text, count = rewrite_chunk(chunk)
    assert count == 1 and MARK in text
    assert text.count("XMM_SCALAR(MEMF(eax))") == 1
    assert rewrite_chunk(text) == (text, 0)
