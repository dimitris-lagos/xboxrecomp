"""--mmio-functions: the device-aware rewrite of a lifted function's accesses."""
import pytest

from tools.recomp.mmio_access import rewrite_mmio_accesses as rw


def test_read_and_write():
    assert rw("eax = MEM32(ecx + 8);") == "eax = MEMIO32(ecx + 8);"
    assert rw("MEM32(ecx + 0x4D8) = esi;") == "MEMIO32_W(ecx + 0x4D8, esi);"


def test_every_width_and_the_signed_and_float_forms():
    for name in ("MEM8", "MEM16", "MEM32", "MEM64", "MEMF", "MEMD",
                 "SMEM8", "SMEM16", "SMEM32", "SMEM64"):
        io = name.replace("MEM", "MEMIO", 1)
        assert rw(f"x = {name}(a);") == f"x = {io}(a);"
        assert rw(f"{name}(a) = x;") == f"{io}_W(a, x);"


def test_nested_accesses_in_the_address_and_the_value():
    src = "MEM32(MEM32(ecx) + 0x34) = MEM32(edx) | ZX16(MEM16(eax + 0x80));"
    assert rw(src) == ("MEMIO32_W(MEMIO32(ecx) + 0x34, "
                       "MEMIO32(edx) | ZX16(MEMIO16(eax + 0x80)));")


def test_read_modify_write_reads_through_the_accessor_too():
    assert rw("MEM32(ecx + 0x4D4) = MEM32(ecx + 0x4D4) & 0;") == \
        "MEMIO32_W(ecx + 0x4D4, MEMIO32(ecx + 0x4D4) & 0);"


def test_comparison_is_not_a_store():
    assert rw("if (MEM32(a) == 0) goto x;") == "if (MEMIO32(a) == 0) goto x;"


def test_comments_and_strings_are_left_alone():
    src = ('/* cmp MEM32(ebp + -4), 0x61A8 */ RECOMP_TRACE("MEM32(x) = y");'
           ' // MEM8(z) = 1\n')
    assert rw(src) == src
    # A comment that looks like a store must not swallow the code after it.
    src = "/* MEM32(a) = b */ eax = MEM8(c);"
    assert rw(src) == "/* MEM32(a) = b */ eax = MEMIO8(c);"


def test_longer_names_and_other_macros_are_not_accessors():
    src = "RECOMP_MEM32(a) = 1; MEM32_INIT(a, 2); XMEM16(b);"
    assert rw(src) == src


def test_spacing_before_the_assignment():
    assert rw("MEMF(a)   =  (float)x;") == "MEMIOF_W(a, (float)x);"


def test_a_store_value_with_a_semicolon_inside_parentheses_is_kept_whole():
    src = "MEM32(a) = f((b, c));"
    assert rw(src) == "MEMIO32_W(a, f((b, c)));"


def test_a_whole_lifted_function_round_trips_without_plain_accesses():
    body = """void sub_0048399C(void)
{
loc_0048399C: ;
    PUSH32(esp, ebp);
    edx = MEM32(ecx + 0x418);
    eax = ZX16(MEM16(eax + 0x80));
    ebx = MEM32(-25157620);
    MEM32(ebp + -4) = eax; /* MEM32 store */
    if (CMP_B(_fa, _fb)) goto loc_00483AAB; /* jb */
}
"""
    out = rw(body)
    assert "MEMIO32(-25157620)" in out
    assert "MEMIO32_W(ebp + -4, eax); /* MEM32 store */" in out
    # PUSH32 is a macro over the stack: left to its own definition.
    assert "PUSH32(esp, ebp);" in out
    import re
    code = re.sub(r"/\*.*?\*/", "", out)
    assert not re.search(r"(?<![A-Za-z0-9_])S?MEM(8|16|32|64|F|D)\(", code)


def test_unbalanced_input_is_refused():
    with pytest.raises(ValueError):
        rw("x = MEM32(a;")
