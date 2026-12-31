"""
Self-check for tools.recomp.optimize: the command gives the same tree as the
translator and the passes called one by one, and never leaves a tree that looks
finished when it is not.

Run: py -3 tools/recomp/test_optimize.py
"""
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.conformance import mkxbe  # noqa: E402
from tools.recomp import optimize  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
VA = mkxbe.TEXT_VA

# One function in 32 bytes. Between them they give every pass something to do.
FUNCS = [
    # add3(a, b, c)
    bytes.fromhex("558bec" "8b4508" "03450c" "034510" "5d" "c3"),
    # push 1 / push 2 / push 3 / call add3 / add esp, 12 / ret
    bytes.fromhex("6a01" "6a02" "6a03") + b"\xe8" + struct.pack("<i", -0x2B) + bytes.fromhex("83c40c" "c3"),
    # *(float *)a += *(float *)b, in SSE
    bytes.fromhex("8b442404" "8b4c2408" "f30f1000" "f30f5801" "f30f1100" "c3"),
    # a * b, in x87
    bytes.fromhex("d9442404" "d84c2408" "c3"),
    # a / b, unsigned
    bytes.fromhex("8b442404" "33d2" "f7742408" "c3"),
    # a / b, signed
    bytes.fromhex("8b442404" "8b4c2408" "99" "f7f9" "c3"),
    # *(int *)a = *(int *)b / c in 8 bits
    bytes.fromhex("8b4c2404" "8b442408" "8b00" "f674240c" "8901" "c3"),
    # if (a) jump into the middle of the first function
    bytes.fromhex("8b442404" "85c0" "0f85") + struct.pack("<i", 6 - (32 * 7 + 12)) + bytes.fromhex("c3"),
]


class Title:
    def __init__(self, tmp, funcs=len(FUNCS)):
        self.dir = Path(tmp)
        self.xbe = self.dir / "default.xbe"
        saved, mkxbe.FUNCS = mkxbe.FUNCS, [f + b"\xcc" * (32 - len(f)) for f in FUNCS]
        try:
            self.xbe.write_bytes(mkxbe.build())
        finally:
            mkxbe.FUNCS = saved
        for d in ("disasm", "func_id", "abi"):
            (self.dir / d).mkdir(exist_ok=True)
        self.functions(funcs)
        self.manual = self.dir / "manual.c"
        self.manual.write_text("void sub_%08X(void);\n" % VA)
        self.gen = self.dir / "gen"

    def functions(self, count):
        (self.dir / "disasm" / "functions.json").write_text(json.dumps(
            [{"start": "0x%08X" % (VA + 32 * i), "end": "0x%08X" % (VA + 32 * i + len(f)), "size": len(f),
              "name": "sub_%08X" % (VA + 32 * i)} for i, f in enumerate(FUNCS[:count])]))

    def options(self, gen, *more):
        d = self.dir
        return [str(self.xbe), "--all", "--split", "2", "--disasm-dir", str(d / "disasm"), "--func-id-dir",
                str(d / "func_id"), "--abi-dir", str(d / "abi"), "--gen-dir", str(gen), "-o", str(d / "out"), *more]

    def optimize(self, profile, *more):
        return optimize.run(self.options(self.gen, "--profile", profile, "--manual", str(self.manual), *more))


SIGNED = re.compile(rb"#define RECOMP_OPTIMIZE_XP\r?\n")


def _tree(path):
    return {p.name: p.read_bytes() for p in Path(path).iterdir()
            if p.name not in (optimize.MANIFEST, optimize.REPORT)}


def _code(path):
    """The tree without its line ends and empty lines: reg_cache sets those differently over a whole file."""
    return {name: [line for line in text.splitlines() if line] for name, text in _tree(path).items()}


def _module(name, *args):
    r = subprocess.run([sys.executable, "-m", name, *map(str, args)], cwd=ROOT, capture_output=True, text=True,
                       env=dict(os.environ, PYTHONHASHSEED="0", PYTHONIOENCODING="utf-8"))
    assert r.returncode == 0, r.stdout + r.stderr


def _cached(title, gen, *more):
    """The translator's tree with its registers in locals, without the command."""
    _module("tools.recomp", *title.options(gen, *more))
    _module("tools.recomp.reg_cache", *sorted(gen.glob("recomp_[0-9]*.c")), "-o", gen)


@pytest.fixture
def title(tmp_path):
    return Title(tmp_path)


def test_pc_is_the_passes_one_by_one(title):
    assert title.optimize("pc", "--without", "c_forms,dispatch_hash") == 0
    want = title.dir / "want"
    _cached(title, want)
    _module("tools.recomp.host_sse", "--gen", want)
    _module("tools.recomp.x87_locals", "--gen", want)
    _module("tools.recomp.reg_liveness", "--gen", want, "--image", title.xbe, "--manual", title.manual)
    assert _code(title.gen) == _code(want)
    assert b"RECOMP_REG_CACHE" in _tree(want)["recomp_0000.c"]


def test_xp_is_the_passes_one_by_one(title):
    leaf = title.dir / "leaf.h"
    leaf.write_text("/* no replacement */\n")
    assert title.optimize("xp", "--leaf", str(leaf), "--no-sse-through-pointers",
                          "--without", "c_forms,dispatch_hash") == 0
    want = title.dir / "want"
    _cached(title, want)
    see = ["--no-sse-through-pointers", "--image", title.xbe, "--manual", title.manual]
    _module("tools.recomp.host_sse", "--gen", want)
    _module("tools.recomp.x87_locals", "--gen", want, "--leaf", leaf)
    _module("tools.recomp.sse_forms", "--gen", want, *see)
    for header in (ROOT / "templates" / "runtime").glob("recomp_*.h"):
        shutil.copyfile(header, want / header.name)
    _module("tools.recomp.reg_liveness", "--gen", want, *see)
    signed = SIGNED.pattern.replace(rb"\r?\n", b"")
    assert {k: [line for line in v if line != signed] for k, v in _code(title.gen).items()} == _code(want)
    got = _tree(title.gen)
    code = b"".join(v for k, v in got.items() if k.endswith(".c"))
    for mark in (b"RECOMP_HOST_SSE", b"RECOMP_REG_CACHE"):
        assert mark in code


def test_xp_code_is_signed_and_other_code_is_not(title):
    title.optimize("xp")
    code = {k: v for k, v in _tree(title.gen).items() if k.endswith(".c")}
    assert "recomp_dispatch.c" in code
    for name, text in code.items():
        assert len(SIGNED.findall(text)) == 1 and SIGNED.search(text).start() < text.index(b"#include"), name
    title.optimize("pc")
    assert not any(SIGNED.search(v) for v in _tree(title.gen).values())


@pytest.mark.skipif(not shutil.which("cl"), reason="no cl on PATH")
def test_a_build_for_xp_takes_only_signed_code(title):
    def compiles(name):
        r = subprocess.run(["cl", "/nologo", "/Zs", "/W0", "/DRECOMP_NEEDS_OPTIMIZE_XP=1", str(title.gen / name)],
                           cwd=title.dir, capture_output=True, text=True, errors="replace")
        assert r.returncode == 0 or "--profile xp" in r.stdout, r.stdout
        return r.returncode == 0

    title.optimize("pc")
    assert not compiles("recomp_0000.c") and not compiles("recomp_dispatch.c")
    title.optimize("xp")
    assert compiles("recomp_0000.c") and compiles("recomp_dispatch.c")
    (title.gen / "own.c").write_text('#include "recomp_types.h"\n')
    assert compiles("own.c")


def test_every_pass_finds_its_work(title):
    """Counts by hand from FUNCS: a pass that finds less no longer fits the lifter's text."""
    mmio = title.dir / "mmio.json"
    mmio.write_text(json.dumps(["0x%08X" % VA]))
    title.optimize("xp", "--mmio-functions", str(mmio), "--entry-stubs")
    done = json.loads((title.gen / optimize.REPORT).read_text())["done"]
    assert done["c_forms"] == {"division": 2, "division left": 0}
    # add3 itself, and the copy of it that the last function jumps into.
    assert done["mmio_access"] == {"listed": 1, "functions": 2}
    assert done["reg_cache"] == {"cached": len(FUNCS)}
    assert done["host_sse"] == ["8 functions in 4 files"]
    assert done["x87_locals"] == ["1 functions in 1 files"]
    assert done["sse_forms"][0].startswith("memory operands 1 in arithmetic")
    code = b"".join(v for k, v in _tree(title.gen).items() if k.endswith(".c"))
    assert code.count(b"recomp_udiv32(") == code.count(b"recomp_sdiv32(") == 1
    assert b"div r/m8" in code
    assert b"g_hash" in code and b"g_flat" not in code
    # Three reads of arguments in each of the two.
    assert code.count(b"MEMIO32(") + code.count(b"MEMIO32_STACK(") >= 6


def test_mmio_reaches_a_function_and_the_entries_into_it(title):
    """An entry into the middle is a copy of the function: the pass sees the address of the whole one."""
    mmio = title.dir / "mmio.json"
    mmio.write_text(json.dumps(["0x%08X" % VA]))
    title.optimize("pc", "--without", "c_forms,dispatch_hash,host_sse,x87_locals,reg_liveness",
                   "--mmio-functions", str(mmio), "--entry-stubs")
    want = title.dir / "want"
    _cached(title, want, "--entry-stubs")
    got, want = _code(title.gen), _code(want)
    assert got.keys() == want.keys()
    changed = set()
    for name in got:
        inside = ""
        for line, plain in zip(got[name], want[name], strict=True):
            inside = line if line.startswith(b"void sub_") else inside
            if line != plain:
                assert line.replace(b"MEMIO", b"MEM") == plain
                changed.add(inside)
    done = json.loads((title.gen / optimize.REPORT).read_text())["done"]
    assert len(changed) == done["mmio_access"]["functions"] == 2


def test_it_stops_when_the_translator_lost_a_hook(title, monkeypatch):
    from tools.recomp import translator
    monkeypatch.delattr(translator.BatchTranslator, "record_pass")
    with pytest.raises(RuntimeError, match="record_pass"):
        title.optimize("pc")
    assert not title.gen.exists()


def test_a_second_run_touches_nothing(title):
    title.optimize("pc")
    for p in title.gen.iterdir():
        os.utime(p, (1, 1))
    title.optimize("pc")
    assert {p.name for p in title.gen.iterdir() if p.stat().st_mtime != 1} == {optimize.MANIFEST}


def test_files_that_are_no_longer_made_go_and_others_stay(title):
    title.optimize("pc")
    (title.gen / "mine.c").write_text("/* the title's */\n")
    assert (title.gen / "recomp_0002.c").exists()
    title.functions(2)
    title.optimize("pc")
    assert not (title.gen / "recomp_0002.c").exists()
    assert (title.gen / "mine.c").exists()


def test_an_interrupted_run_is_not_taken_for_a_finished_one(title, monkeypatch):
    title.optimize("pc")
    title.functions(2)
    copy, calls = shutil.copyfile, []

    def dies(src, dst):
        if Path(dst).parent == title.gen:
            calls.append(dst)
            if len(calls) == 2:
                raise OSError("disk full")
        return copy(src, dst)

    monkeypatch.setattr(shutil, "copyfile", dies)
    with pytest.raises(OSError):
        title.optimize("pc")
    monkeypatch.undo()
    assert not (title.gen / optimize.MANIFEST).exists()
    assert title.optimize("pc", "--check") == 1
    # The next run knows which files are its own, without --replace.
    assert title.optimize("pc") == 0
    assert not (title.gen / "recomp_0002.c").exists()
    assert title.optimize("pc", "--check") == 0
    assert not list(title.dir.glob("gen.staging-*"))


def test_check_sees_what_changed(title):
    title.optimize("pc")
    assert title.optimize("pc", "--check") == 0
    assert title.optimize("pc", "--check", "--back-edge-yield") == 1
    assert title.optimize("xp", "--check") == 1
    chunk = title.gen / "recomp_0000.c"
    before = chunk.read_bytes()
    chunk.write_bytes(before + b"\n")
    assert title.optimize("pc", "--check") == 1
    chunk.write_bytes(before)
    assert title.optimize("pc", "--check") == 0
    title.functions(2)
    assert title.optimize("pc", "--check") == 1


def test_the_manifest_holds_no_path(title):
    title.optimize("xp", "--exclude-manual", str(title.manual))
    for name in (optimize.MANIFEST, optimize.REPORT):
        text = (title.gen / name).read_text()
        assert str(title.dir) not in text and json.dumps(str(title.dir))[1:-1] not in text


def test_a_tree_made_by_the_translator_alone_needs_replace(title):
    _module("tools.recomp", *title.options(title.gen))
    (title.gen / "recomp_0099.c").write_text("stale\n")
    with pytest.raises(optimize.Refused, match="--replace"):
        title.optimize("pc")
    assert (title.gen / "recomp_0099.c").exists()
    assert title.optimize("pc", "--replace") == 0
    assert not (title.gen / "recomp_0099.c").exists()


@pytest.mark.parametrize("profile, more, why", [
    ("pc", ["--reg-cache"], "profile decides"),
    ("pc", ["-f", "0x11000"], "writes no tree"),
    ("pc", ["--split-functions", "100"], "--split-functions"),
    ("pc", ["--split", "0"], "at least 1"),
    ("pc", ["--without", "nonsense"], "unknown pass"),
    ("pc", ["--leaf", "x.h", "--without", "x87_locals"], "x87_locals"),
    ("pc", ["--without", "reg_cache"], "leave both out"),
    ("xp", ["--without", "reg_cache"], "leave both out"),
    ("xp", ["--without", "host_sse"], "leave both out"),
])
def test_what_does_not_go_together_is_refused(title, profile, more, why):
    with pytest.raises(optimize.Refused, match=why):
        title.optimize(profile, *more)
    assert not title.gen.exists()


@pytest.mark.parametrize("profile", ["pc", "xp"])
def test_the_titles_own_c_must_be_named(title, profile):
    with pytest.raises(optimize.Refused, match="--manual"):
        optimize.run(title.options(title.gen, "--profile", profile))
    assert optimize.run(title.options(title.gen, "--profile", profile, "--manual")) == 0


def test_places_that_overlap_are_refused(title):
    with pytest.raises(optimize.Refused, match="summary"):
        optimize.run(title.options(title.gen, "--profile", "pc", "--manual", "-o", str(title.gen / "out")))
    with pytest.raises(optimize.Refused, match="input"):
        optimize.run(title.options(title.dir, "--profile", "pc", "--manual"))


def test_the_summary_names_the_files_where_they_are(title):
    title.optimize("pc")
    files = json.loads((title.dir / "out" / "summary.json").read_text())["files"]
    assert files and all(Path(f).parent == title.gen and Path(f).exists() for f in files)


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q"]))
