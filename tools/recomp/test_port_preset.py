"""
Self-check for XBOXRECOMP_PRESET (cmake/xboxrecomp_port.cmake): the defaults it
gives, what wins over them, and that a build directory keeps its preset.

Run: py -3 tools/recomp/test_port_preset.py

The file is included by a project without a compiler that says it is a 32-bit
MSVC build, so this takes a second and needs only CMake.
"""
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
CMAKE = shutil.which("cmake")
NAMES = ("ADDR_MASK", "FIXED_BASE", "X86_ARCH", "XP_TARGET", "IDENTITY_LAYOUT")

PROJECT = """cmake_minimum_required(VERSION 3.20)
project(preset LANGUAGES NONE)
set(MSVC 1)
set(CMAKE_SIZEOF_VOID_P 4)
%s
include("%s")
foreach(n %s)
    message(STATUS "<${n}=${XBOXRECOMP_${n}}>")
endforeach()
message(STATUS "<defs=${_xbr_addr_mask_defs}>")
"""

pytestmark = pytest.mark.skipif(not CMAKE, reason="no cmake on PATH")


class Build:
    def __init__(self, tmp, before=""):
        self.src, self.dir = tmp / "src", tmp / "build"
        self.src.mkdir()
        port = (ROOT / "cmake" / "xboxrecomp_port.cmake").as_posix()
        (self.src / "CMakeLists.txt").write_text(PROJECT % (before, port, " ".join(NAMES)))
        (tmp / "thunks.obj").write_bytes(b"")
        self.thunks = "-DXBOXRECOMP_XP_THUNKS_OBJ=" + (tmp / "thunks.obj").as_posix()

    def configure(self, *args):
        """{name: value} the settings ended with, or the error text."""
        r = subprocess.run([CMAKE, "-S", self.src, "-B", self.dir, *args], capture_output=True, text=True)
        if r.returncode:
            return " ".join(r.stderr.split())
        return dict(re.findall(r"<(\w+)=(.*)>", r.stdout))


@pytest.fixture
def build(tmp_path):
    return Build(tmp_path)


def test_without_a_preset_nothing_changes(build):
    assert build.configure() == {"ADDR_MASK": "OFF", "FIXED_BASE": "", "X86_ARCH": "SSE2", "XP_TARGET": "OFF",
                                 "IDENTITY_LAYOUT": "OFF", "defs": ""}


def test_xp_is_the_four_settings(build):
    xp = build.configure("-DXBOXRECOMP_PRESET=xp", build.thunks)
    assert xp == {"ADDR_MASK": "ON", "FIXED_BASE": "0x10010000", "X86_ARCH": "SSE", "XP_TARGET": "ON",
                  "IDENTITY_LAYOUT": "OFF", "defs": "RECOMP_ADDR_MASK=0x8FFFFFFFu;RECOMP_FIXED_BASE=0x10010000u"}
    assert build.configure() == xp      # and again, from the cache


def test_a_setting_somebody_gave_wins(build):
    xp = build.configure("-DXBOXRECOMP_PRESET=xp", build.thunks, "-DXBOXRECOMP_X86_ARCH=IA32",
                         "-DXBOXRECOMP_FIXED_BASE=0")
    assert (xp["X86_ARCH"], xp["FIXED_BASE"]) == ("IA32", "0")
    assert "RECOMP_FIXED_BASE=0u" in xp["defs"]


def test_an_option_of_the_parent_project_wins(tmp_path):
    xp = Build(tmp_path, "set(XBOXRECOMP_XP_TARGET OFF)").configure("-DXBOXRECOMP_PRESET=xp")
    assert (xp["XP_TARGET"], xp["ADDR_MASK"], xp["X86_ARCH"]) == ("OFF", "ON", "SSE")


def test_identity_layout_sets_its_own_base(build):
    xp = build.configure("-DXBOXRECOMP_PRESET=xp", build.thunks, "-DXBOXRECOMP_IDENTITY_LAYOUT=ON")
    assert "RECOMP_FIXED_BASE=0u;RECOMP_IDENTITY_LAYOUT=1" in xp["defs"]


def test_a_build_directory_keeps_its_preset(build):
    build.configure()
    assert "use a new build directory" in build.configure("-DXBOXRECOMP_PRESET=xp", build.thunks)
    assert build.configure("-DXBOXRECOMP_PRESET=")["ADDR_MASK"] == "OFF"


def test_a_directory_from_before_presets(build):
    build.configure()
    forget = "-UXBOXRECOMP_PRESET*"
    assert "use a new build directory" in build.configure(forget, "-DXBOXRECOMP_PRESET=xp", build.thunks)
    assert build.configure(forget)["ADDR_MASK"] == "OFF"


def test_xp_without_the_thunks_can_be_repeated_with_them(build):
    assert "XBOXRECOMP_XP_THUNKS_OBJ" in build.configure("-DXBOXRECOMP_PRESET=xp")
    assert build.configure("-DXBOXRECOMP_PRESET=xp", build.thunks)["XP_TARGET"] == "ON"


def test_an_unknown_preset_is_refused(build):
    assert "must be empty or xp" in build.configure("-DXBOXRECOMP_PRESET=vista")


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q"]))
