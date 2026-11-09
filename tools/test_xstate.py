import json

from tools.xstate import main

BASE = 0x7FF600000000

MAP = """\
 forza_like

 Preferred load address is 0000000140000000

  Address         Publics by Value              Rva+Base               Lib:Object

 0001:00000000       sub_00012000               0000000140001000 f   recomp_0001.obj
 0001:00001000       sub_00013000_gen           0000000140002000 f   recomp_0001.obj
 0001:00002000       bridge_KeWaitForSingleObject 0000000140003000 f   xbox_kernel:kernel_bridge.obj
 0001:00002100       kernel_thunk_dispatch      0000000140003100 f   xbox_kernel:kernel_bridge.obj
 0002:00000010       $unwind$sub_00012000       0000000140010010     recomp_0001.obj
"""

KERNEL_SOURCE = """\
    case 99:  return 12;  /* KeDelayExecutionThread (3) */
    case 159: return 20;  /* KeWaitForSingleObject (5) */
    case 255: return 40;  /* PsCreateSystemThreadEx (10) */
"""

FUNCTIONS = [
    {"start": "0x00012000", "end": "0x00012100", "name": "sub_00012000"},
    {"start": "0x00013000", "end": "0x00013080", "name": "sub_00013000"},
]


def snapshot(seq, kernel_calls_main, frames_worker):
    return {
        "format": "xboxrecomp-snapshot-1", "seq": seq, "reason": "stall",
        "uptime_ms": 10000 + seq * 1000, "host_stacks": True,
        "module_base": f"0x{BASE:X}", "frames": 100, "ms_since_frame": 4000,
        "frame_ms_avg": 16.7, "stall_ms": 3000, "guest_cpu_owner_tid": 0,
        "icalls": 5, "icall_recent": ["0x00000000", "0x00012000"],
        "threads": [
            {"tid": 1, "role": "guest-main", "alive": True, "suspended": True,
             "regs": {"eax": "0x00000001", "esp": "0x00F7FF00"},
             "kernel_calls": kernel_calls_main,
             "nesting": [{"ordinal": 255, "ms": 9000}, {"ordinal": 0, "ms": 9000},
                         {"ordinal": 159, "ms": 4000}],
             "kernel_call": {"ordinal": 159, "caller": "0x00012050", "esp": "0x00F7FF00",
                             "ms": 4000, "args": ["0x00001234", "0x00000000"]},
             "host_frames": [f"0x{BASE + 0x3010:X}", f"0x{BASE + 0x3120:X}",
                             f"0x{BASE + 0x1050:X}", f"0x{BASE + 0x2020:X}", "0x7FFD00000000"],
             "guest_stack": {"esp": "0x00F7FF00",
                             "words": ["0x00000000", "0x00012050", "0x00012000", "0x00013010"]}},
            {"tid": 2, "role": "guest-worker", "alive": True, "suspended": True,
             "regs": {"eax": "0x00000002"}, "kernel_calls": 7, "kernel_call": None,
             "host_frames": frames_worker,
             "guest_stack": {"esp": "0x00800000", "words": []}},
            {"tid": 3, "role": "guest-worker", "alive": False, "suspended": False,
             "regs": {"eax": "0x00000000"}, "kernel_calls": 0, "kernel_call": None,
             "host_frames": [], "guest_stack": {"esp": "0x00000000", "words": []}},
        ],
        "fibers_suspended": 1,
        "fibers": [
            {"esp": "0x01FB528C", "owner_tid": 1, "thread_context": False,
             "regs": {"esp": "0x01FB528C"},
             "host_frames": [f"0x{BASE + 0x2040:X}"],
             "guest_stack": {"esp": "0x01FB528C", "words": ["0x00013020"]}},
        ],
    }


def run(tmp_path, capsys, snaps):
    (tmp_path / "game.map").write_text(MAP)
    (tmp_path / "kernel_bridge.c").write_text(KERNEL_SOURCE)
    (tmp_path / "functions.json").write_text(json.dumps(FUNCTIONS))
    (tmp_path / "names.json").write_text(json.dumps({"0x00012000": "Game_Loop"}))
    paths = []
    for i, s in enumerate(snaps):
        p = tmp_path / f"s{i}.json"
        p.write_text(json.dumps(s))
        paths.append(str(p))
    assert main(paths + ["--map", str(tmp_path / "game.map"),
                         "--names", str(tmp_path / "names.json"),
                         "--functions", str(tmp_path / "functions.json"),
                         "--kernel-source", str(tmp_path / "kernel_bridge.c")]) == 0
    return capsys.readouterr().out


def test_host_frames_become_the_guest_call_chain(tmp_path, capsys):
    out = run(tmp_path, capsys, [snapshot(1, 10, [f"0x{BASE + 0x1010:X}"])])
    # Runtime frames fold into one line; guest functions get their names.
    assert "[runtime] bridge_KeWaitForSingleObject < kernel_thunk_dispatch" in out
    assert "    sub_00012000 Game_Loop" in out
    # A _gen body is the guest function it wraps.
    assert "    sub_00013000\n" in out
    # Outside the executable: kept as an address.
    assert "<0x7FFD00000000>" in out


def test_kernel_call_is_named_with_its_call_site(tmp_path, capsys):
    out = run(tmp_path, capsys, [snapshot(1, 10, [])])
    assert "in KeWaitForSingleObject (ordinal 159) for 4.0 s" in out
    assert "called from 0x00012050 in sub_00012000 Game_Loop" in out
    assert "thread 2 guest-worker: running guest code" in out


def test_guest_stack_scan_keeps_return_addresses_only(tmp_path, capsys):
    out = run(tmp_path, capsys, [snapshot(1, 10, [])])
    assert "[esp+0x4] 0x00012050 in sub_00012000 Game_Loop" in out
    # A function's entry is a pointer, not a return address.
    assert "[esp+0x8]" not in out
    assert "[esp+0xC] 0x00013010 in sub_00013000" in out


def test_suspended_fiber_shows_where_it_stopped(tmp_path, capsys):
    out = run(tmp_path, capsys, [snapshot(1, 10, [])])
    assert "fiber at esp 0x01FB528C, last ran on tid 1" in out
    assert "call chain at suspension, innermost first:\n    sub_00013000" in out


def test_two_snapshots_say_what_did_not_move(tmp_path, capsys):
    same = [f"0x{BASE + 0x1010:X}"]
    out = run(tmp_path, capsys, [snapshot(1, 10, same), snapshot(2, 25, same)])
    assert "thread 1 guest-main: 15 kernel call(s)" in out
    assert "thread 2 guest-worker: NOTHING MOVED (stuck)" in out
    assert "fiber at esp 0x01FB528C: still suspended there" in out


def test_nesting_and_exited_threads(tmp_path, capsys):
    out = run(tmp_path, capsys, [snapshot(1, 10, [])])
    assert "  via PsCreateSystemThreadEx > [guest] > KeWaitForSingleObject" in out
    assert "thread 3 guest-worker: exited" in out
    # An exited thread's registers went with it: no line of zeros.
    assert "eax=00000000" not in out.split("thread 3 guest-worker: exited")[1].split("\n\n")[0]
