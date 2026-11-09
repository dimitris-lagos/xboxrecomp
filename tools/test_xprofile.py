"""tools/xprofile.py against synthetic timing-profile dumps.

Runs under pytest (tmp_path, capsys), and also without it:
    py -3 tools/test_xprofile.py [--tmp DIR]
"""

import contextlib
import io
import json
import os
import sqlite3
import sys

if __name__ == "__main__":
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir))

from tools.xprofile import main


def dump(seq, funcs, edges=(), reason="periodic"):
    """A dump as recomp_profile.c writes it; funcs: (va, calls, self_ns, incl_ns)."""
    return {
        "format": "xboxrecomp-profile", "version": 1, "reason": reason, "seq": seq,
        "timestamp": "2026-01-01T00:00:00Z", "start_time": "2026-01-01T00:00:00Z",
        "elapsed_s": 30.0, "pid": 1, "host_module_base": "0x0000000140000000",
        "build_id": "pe:00000000:00100000", "guest_image": {"lo": "0x00010000", "hi": "0x00400000"},
        "clock": "rdtsc", "tick_hz": 3000000000, "threads": 2,
        "dropped": {"functions": 0, "edges": 0, "threads": 0, "too_deep": 0,
                    "unwound": 0, "mismatched": 0},
        "functions": [
            {"va": f"0x{va:08X}", "calls": calls, "completed": calls,
             "incl_min_ns": incl // max(calls, 1), "incl_max_ns": incl // max(calls, 1) * 2,
             "incl_total_ns": incl, "self_total_ns": self_ns}
            for va, calls, self_ns, incl in funcs],
        "edges": [{"caller": f"0x{a:08X}", "callee": f"0x{b:08X}", "calls": n}
                  for a, b, n in edges],
    }


RUN1 = dump(1, [
    (0x00011000, 1000, 5_000_000, 5_000_000),     # hot leaf, unnamed
    (0x00012000, 10, 1_000_000, 9_000_000),       # caller, named below
    (0x00013000, 5000, 2_000_000, 2_000_000),     # often called, unnamed
    (0x00014000, 1, 8_000_000, 8_000_000),        # slow but once
], edges=[(0x00012000, 0x00011000, 1000), (0, 0x00012000, 10)])

RUN2 = dump(2, [
    (0x00011000, 1000, 1_000_000, 1_000_000),     # got faster
    (0x00012000, 10, 1_000_000, 5_000_000),
    (0x00015000, 7, 700_000, 700_000),            # new in run 2
], reason="exit")


def write(path, data):
    with open(path, "w", encoding="utf-8") as f:
        json.dump(data, f)
    return str(path)


def run(capsys, *argv):
    assert main([str(a) for a in argv]) == 0
    return capsys.readouterr().out


def setup_db(tmp_path, capsys):
    db = tmp_path / "prof.sqlite"
    names = write(tmp_path / "names.json", {
        "0x00012000": "Game_UpdateFrame",
        "0x00014000": {"name": "Loader_ReadAll", "confidence": 0.8},
        "0x00013000": "sub_00013000",               # generic: ignored
    })
    modules = write(tmp_path / "modules.json",
                    {"function_index": {"0x00011000": "physics", "0x00013000": "physics",
                                        "0x00012000": "game"}})
    out = run(capsys, "import", write(tmp_path / "a.json", RUN1), "--db", db,
              "--label", "baseline", "--names", names, "--modules", modules)
    assert out.startswith("run 1: 4 functions")
    out = run(capsys, "import", write(tmp_path / "b.json", RUN2), "--db", db)
    assert out.startswith("run 2: 3 functions")
    return db


def test_import_tables(tmp_path, capsys):
    db = setup_db(tmp_path, capsys)
    con = sqlite3.connect(db)
    assert con.execute("SELECT id, label, reason, threads FROM runs ORDER BY id").fetchall() == \
        [(1, "baseline", "periodic", 2), (2, None, "exit", 2)]
    assert con.execute("SELECT name, module, confidence FROM functions WHERE va = ?",
                       (0x00014000,)).fetchone() == ("Loader_ReadAll", None, 0.8)
    assert con.execute("SELECT name, module FROM functions WHERE va = ?",
                       (0x00013000,)).fetchone() == (None, "physics")
    assert con.execute("SELECT calls, self_total, incl_total FROM samples WHERE run = 1 AND va = ?",
                       (0x00011000,)).fetchone() == (1000, 5_000_000, 5_000_000)
    assert con.execute("SELECT caller, callee, calls FROM edges WHERE run = 1 ORDER BY caller"
                       ).fetchall() == [(0, 0x00012000, 10), (0x00012000, 0x00011000, 1000)]
    con.close()


def test_import_rejects_other_json(tmp_path, capsys):
    db = tmp_path / "prof.sqlite"
    bad = write(tmp_path / "bad.json", {"format": "xboxrecomp-snapshot-1"})
    assert main(["import", bad, "--db", str(db)]) == 1
    assert "not a xboxrecomp-profile dump" in capsys.readouterr().err


def test_top_orders(tmp_path, capsys):
    db = setup_db(tmp_path, capsys)
    def vas(*extra):
        return [d["va"] for d in json.loads(run(capsys, "top", "--db", db, "--json", *extra))]
    # Latest run by default.
    assert vas() == ["0x00011000", "0x00012000", "0x00015000"]
    assert vas("--run", 1) == ["0x00014000", "0x00011000", "0x00013000", "0x00012000"]
    assert vas("--run", 1, "--by", "calls") == ["0x00013000", "0x00011000", "0x00012000",
                                               "0x00014000"]
    assert vas("--run", 1, "--by", "incl", "-n", 2) == ["0x00012000", "0x00014000"]
    assert vas("--run", 1, "--by", "avg")[0] == "0x00014000"
    assert vas("--run", 1, "--unnamed") == ["0x00011000", "0x00013000"]
    assert vas("--run", 1, "--module", "physics") == ["0x00011000", "0x00013000"]
    rows = json.loads(run(capsys, "top", "--db", db, "--run", 1, "--json", "-n", 1))
    assert rows[0]["name"] == "Loader_ReadAll"
    assert abs(rows[0]["self_pct"] - 50.0) < 1e-9
    text = run(capsys, "top", "--db", db, "--run", 1)
    assert "Loader_ReadAll" in text and "0x00013000" in text


def test_diff(tmp_path, capsys):
    db = setup_db(tmp_path, capsys)
    rows = json.loads(run(capsys, "diff", "--db", db, "--run", 1, "--run", 2, "--json"))
    by = {d["va"]: d for d in rows}
    assert rows[0]["va"] == "0x00014000"            # biggest self change: gone in run 2
    assert by["0x00014000"]["only"] == "a"
    assert by["0x00015000"]["only"] == "b"
    assert by["0x00011000"]["self_delta_ns"] == -4_000_000
    assert by["0x00012000"]["self_delta_ns"] == 0
    assert "only b" in run(capsys, "diff", "--db", db, "--run", 1, "--run", 2)


def test_todo_is_the_naming_queue(tmp_path, capsys):
    db = setup_db(tmp_path, capsys)
    rows = json.loads(run(capsys, "todo", "--db", db, "--run", 1, "--json"))
    # calls x self: 0x13000 (5000 x 2 ms) before 0x11000 (1000 x 5 ms); named ones absent.
    assert [d["va"] for d in rows] == ["0x00013000", "0x00011000"]
    assert rows[1]["callers"] == ["0x00012000"]
    assert abs(rows[0]["score"] - 5000 * 0.002) < 1e-9
    text = run(capsys, "todo", "--db", db, "--run", 1, "-n", 1)
    assert "0x00013000" in text and "0x00011000" not in text


def test_names_update(tmp_path, capsys):
    db = setup_db(tmp_path, capsys)
    names = write(tmp_path / "more.json", {"functions": [
        {"entry": "0x00013000", "name": "Physics_Step", "confidence": "high",
         "module": "physics"},
        {"start": "0x00011000", "name": "FUN_00011000"},        # generic: ignored
    ]})
    assert run(capsys, "names", "--db", db, "--names", names).startswith("1 name")
    rows = json.loads(run(capsys, "todo", "--db", db, "--run", 1, "--json"))
    assert [d["va"] for d in rows] == ["0x00011000"]
    con = sqlite3.connect(db)
    assert con.execute("SELECT name, module, confidence FROM functions WHERE va = ?",
                       (0x00013000,)).fetchone() == ("Physics_Step", "physics", "high")
    con.close()


def test_empty_db(tmp_path, capsys):
    assert main(["top", "--db", str(tmp_path / "empty.sqlite")]) == 1
    assert "no runs" in capsys.readouterr().err


# ---- without pytest ---------------------------------------------------------------

class _Capsys:
    """Enough of pytest's capsys for these tests."""

    def __init__(self):
        self.out, self.err = io.StringIO(), io.StringIO()

    def readouterr(self):
        class R:
            pass
        r = R()
        r.out, r.err = self.out.getvalue(), self.err.getvalue()
        self.out.seek(0)
        self.out.truncate()
        self.err.seek(0)
        self.err.truncate()
        return r


def _run_all(tmp_root):
    import pathlib
    import tempfile
    failed = 0
    tests = [(n, f) for n, f in sorted(globals().items()) if n.startswith("test_")]
    for name, fn in tests:
        cap = _Capsys()
        with tempfile.TemporaryDirectory(dir=tmp_root) as d:
            try:
                with contextlib.redirect_stdout(cap.out), contextlib.redirect_stderr(cap.err):
                    fn(pathlib.Path(d), cap)
                print(f"PASS {name}")
            except Exception as e:                  # report every test, then fail
                failed += 1
                print(f"FAIL {name}: {type(e).__name__}: {e}")
    print(f"RESULT: {'FAIL' if failed else 'PASS'} ({failed} failure(s), {len(tests)} tests)")
    return 1 if failed else 0


if __name__ == "__main__":
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("--tmp", help="directory for the tests' temporary files")
    sys.exit(_run_all(ap.parse_args().tmp))
