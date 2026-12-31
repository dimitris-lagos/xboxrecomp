"""Keep timing profiles (src/kernel/recomp_profile.c) in a local database.

A RECOMP_PROFILE build dumps profile.json: per guest function its calls and
inclusive / self time, per caller->callee pair its calls. One dump answers
"where does this run spend its time"; a database of them answers the
questions that come after: what changed between two runs, which hot
functions still have no name (the order worth naming them in), and what a
module costs. Standard library only (sqlite3).

    py -3 tools/xprofile.py import profile.json --db prof.sqlite [--label text]
        [--names names.json ...] [--modules modules.json]
    py -3 tools/xprofile.py top --db prof.sqlite [--by calls|self|incl|avg|max]
        [--unnamed] [--module X] [--run N] [-n 50] [--json]
    py -3 tools/xprofile.py diff --db prof.sqlite --run A --run B [-n 50] [--json]
    py -3 tools/xprofile.py todo --db prof.sqlite [--run N] [-n 50] [--json]
    py -3 tools/xprofile.py names --db prof.sqlite [--names names.json ...]
        [--modules modules.json]

--names takes the shapes tools/xstate.py takes ({"0x00012345": "Name"}; a
list of {"entry"|"start": "0x...", "name": "..."}; or such a list under
"functions"), and also {"0x...": {"name": ..., "confidence": ...}} or a
"confidence" (and "module") beside a list entry's name. Generic names (sub_*,
FUN_*) are ignored. --modules takes {"function_index": {"0x...": "module"}}.

Times in the database are nanoseconds, as in the dump. `top` and `todo`
read the latest run unless --run says otherwise; `todo` ranks the unnamed
functions by calls x self time, so a function that is both hot and called
often comes first.
"""

import argparse
import datetime
import json
import os
import sqlite3
import sys

try:
    from tools.xstate import GENERIC_NAME_RE, num
except ImportError:                     # run as a script from tools/
    from xstate import GENERIC_NAME_RE, num

FORMAT = "xboxrecomp-profile"

SCHEMA = """
CREATE TABLE IF NOT EXISTS runs (
    id INTEGER PRIMARY KEY,
    label TEXT,
    imported_at TEXT,
    source TEXT,
    timestamp TEXT,
    reason TEXT,
    seq INTEGER,
    elapsed_s REAL,
    tick_hz REAL,
    clock TEXT,
    build_id TEXT,
    host_module_base TEXT,
    threads INTEGER,
    dropped TEXT
);
CREATE TABLE IF NOT EXISTS functions (
    va INTEGER PRIMARY KEY,
    name TEXT,
    module TEXT,
    confidence
);
CREATE TABLE IF NOT EXISTS samples (
    run INTEGER NOT NULL REFERENCES runs(id),
    va INTEGER NOT NULL,
    calls INTEGER,
    completed INTEGER,
    incl_min INTEGER,
    incl_max INTEGER,
    incl_total INTEGER,
    self_total INTEGER,
    PRIMARY KEY (run, va)
);
CREATE TABLE IF NOT EXISTS edges (
    run INTEGER NOT NULL REFERENCES runs(id),
    caller INTEGER NOT NULL,
    callee INTEGER NOT NULL,
    calls INTEGER,
    PRIMARY KEY (run, caller, callee)
);
CREATE INDEX IF NOT EXISTS edges_callee ON edges(run, callee);
"""

ORDER = {
    "calls": "s.calls",
    "self": "s.self_total",
    "incl": "s.incl_total",
    "avg": "CAST(s.incl_total AS REAL) / MAX(s.completed, 1)",
    "max": "s.incl_max",
}


def open_db(path):
    db = sqlite3.connect(path)
    db.row_factory = sqlite3.Row
    db.executescript(SCHEMA)
    return db


def hexva(va):
    return f"0x{va:08X}"


# ---- names and modules ----------------------------------------------------------

def load_names(paths):
    """{va: (name, confidence, module)} from names files; generic names dropped."""
    out = {}
    for path in paths or []:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
        if isinstance(data, dict) and isinstance(data.get("functions"), list):
            data = data["functions"]
        items = []
        if isinstance(data, dict):
            for addr, v in data.items():
                if isinstance(v, dict):
                    items.append((addr, v.get("name"), v.get("confidence"), v.get("module")))
                else:
                    items.append((addr, v, None, None))
        else:
            for e in data:
                if isinstance(e, dict):
                    items.append((e.get("entry", e.get("start")), e.get("name"),
                                  e.get("confidence"), e.get("module")))
        for addr, name, conf, module in items:
            if addr is None or not isinstance(name, str) or not name:
                continue
            if GENERIC_NAME_RE.match(name):
                continue
            out[num(addr)] = (name, conf, module)
    return out


def load_modules(path):
    """{va: module} from {"function_index": {"0x...": "module"}}."""
    if not path:
        return {}
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    index = data.get("function_index", {}) if isinstance(data, dict) else {}
    return {num(addr): mod for addr, mod in index.items() if isinstance(mod, str) and mod}


def apply_names(db, names, modules):
    """Write names and modules; returns how many functions changed."""
    changed = 0
    for va, (name, conf, module) in names.items():
        db.execute("INSERT OR IGNORE INTO functions (va) VALUES (?)", (va,))
        cur = db.execute(
            "UPDATE functions SET name = ?, confidence = COALESCE(?, confidence),"
            " module = COALESCE(?, module) WHERE va = ?", (name, conf, module, va))
        changed += cur.rowcount
    for va, module in modules.items():
        db.execute("INSERT OR IGNORE INTO functions (va) VALUES (?)", (va,))
        cur = db.execute("UPDATE functions SET module = ? WHERE va = ?", (module, va))
        changed += cur.rowcount
    return changed


# ---- import ------------------------------------------------------------------------

def import_dump(db, path, label=None):
    with open(path, encoding="utf-8") as f:
        dump = json.load(f)
    if dump.get("format") != FORMAT:
        raise ValueError(f"{path}: not a {FORMAT} dump")
    cur = db.execute(
        "INSERT INTO runs (label, imported_at, source, timestamp, reason, seq, elapsed_s,"
        " tick_hz, clock, build_id, host_module_base, threads, dropped)"
        " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        (label, datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
         os.path.basename(path), dump.get("timestamp"), dump.get("reason"), dump.get("seq"),
         dump.get("elapsed_s"), dump.get("tick_hz"), dump.get("clock"), dump.get("build_id"),
         dump.get("host_module_base"), dump.get("threads"),
         json.dumps(dump.get("dropped", {}), sort_keys=True)))
    run = cur.lastrowid
    funcs = dump.get("functions", [])
    db.executemany("INSERT OR IGNORE INTO functions (va) VALUES (?)",
                   ((num(fn["va"]),) for fn in funcs))
    db.executemany(
        "INSERT INTO samples (run, va, calls, completed, incl_min, incl_max, incl_total,"
        " self_total) VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
        ((run, num(fn["va"]), fn.get("calls", 0), fn.get("completed", 0),
          fn.get("incl_min_ns", 0), fn.get("incl_max_ns", 0), fn.get("incl_total_ns", 0),
          fn.get("self_total_ns", 0)) for fn in funcs))
    db.executemany(
        "INSERT INTO edges (run, caller, callee, calls) VALUES (?, ?, ?, ?)",
        ((run, num(e["caller"]), num(e["callee"]), e.get("calls", 0))
         for e in dump.get("edges", [])))
    return run, len(funcs)


# ---- queries -------------------------------------------------------------------------

def latest_run(db):
    row = db.execute("SELECT MAX(id) FROM runs").fetchone()
    if row[0] is None:
        raise ValueError("the database has no runs; import a dump first")
    return row[0]


def top(db, by="self", run=None, unnamed=False, module=None, limit=50):
    run = run or latest_run(db)
    where = ["s.run = ?"]
    params = [run]
    if unnamed:
        where.append("f.name IS NULL")
    if module:
        where.append("f.module = ?")
        params.append(module)
    total = db.execute("SELECT COALESCE(SUM(self_total), 0) FROM samples WHERE run = ?",
                       (run,)).fetchone()[0] or 1
    rows = db.execute(
        "SELECT s.*, f.name, f.module, f.confidence FROM samples s"
        " LEFT JOIN functions f ON f.va = s.va"
        f" WHERE {' AND '.join(where)} ORDER BY {ORDER[by]} DESC, s.va LIMIT ?",
        params + [limit]).fetchall()
    return [sample_dict(r, total) for r in rows]


def sample_dict(r, self_sum):
    completed = r["completed"] or 0
    return {
        "va": hexva(r["va"]), "name": r["name"], "module": r["module"],
        "confidence": r["confidence"], "calls": r["calls"], "completed": completed,
        "self_ns": r["self_total"], "incl_ns": r["incl_total"],
        "avg_ns": (r["incl_total"] / completed) if completed else 0.0,
        "min_ns": r["incl_min"], "max_ns": r["incl_max"],
        "self_pct": 100.0 * (r["self_total"] or 0) / self_sum,
    }


def diff(db, run_a, run_b, limit=50):
    def load(run):
        return {r["va"]: r for r in db.execute(
            "SELECT s.*, f.name, f.module FROM samples s LEFT JOIN functions f ON f.va = s.va"
            " WHERE s.run = ?", (run,))}
    a, b = load(run_a), load(run_b)
    out = []
    for va in set(a) | set(b):
        ra, rb = a.get(va), b.get(va)
        ref = rb if rb is not None else ra
        calls_a = ra["calls"] if ra is not None else 0
        calls_b = rb["calls"] if rb is not None else 0
        self_a = ra["self_total"] if ra is not None else 0
        self_b = rb["self_total"] if rb is not None else 0
        out.append({
            "va": hexva(va), "name": ref["name"], "module": ref["module"],
            "calls_a": calls_a, "calls_b": calls_b, "calls_delta": calls_b - calls_a,
            "self_a_ns": self_a, "self_b_ns": self_b, "self_delta_ns": self_b - self_a,
            "only": "a" if rb is None else "b" if ra is None else None,
        })
    out.sort(key=lambda d: (-abs(d["self_delta_ns"]), -abs(d["calls_delta"]), d["va"]))
    return out[:limit]


def todo(db, run=None, limit=50):
    """Unnamed functions ranked by calls x self time: the naming queue."""
    run = run or latest_run(db)
    total = db.execute("SELECT COALESCE(SUM(self_total), 0) FROM samples WHERE run = ?",
                       (run,)).fetchone()[0] or 1
    rows = db.execute(
        "SELECT s.*, f.name, f.module, f.confidence FROM samples s"
        " LEFT JOIN functions f ON f.va = s.va"
        " WHERE s.run = ? AND f.name IS NULL AND s.calls > 0 AND s.self_total > 0"
        " ORDER BY CAST(s.calls AS REAL) * s.self_total DESC, s.va LIMIT ?",
        (run, limit)).fetchall()
    out = []
    for r in rows:
        d = sample_dict(r, total)
        d["score"] = float(r["calls"]) * r["self_total"] / 1e9     # calls x self seconds
        d["callers"] = [hexva(e["caller"]) for e in db.execute(
            "SELECT caller FROM edges WHERE run = ? AND callee = ? ORDER BY calls DESC LIMIT 3",
            (run, r["va"]))]
        out.append(d)
    return out


# ---- output --------------------------------------------------------------------------

def ms(ns):
    return f"{(ns or 0) / 1e6:.3f}"


def us(ns):
    return f"{(ns or 0) / 1e3:.2f}"


def print_table(headers, rows):
    widths = [max(len(str(h)), *(len(str(r[i])) for r in rows)) if rows else len(str(h))
              for i, h in enumerate(headers)]
    print("  ".join(str(h).rjust(w) for h, w in zip(headers, widths)))
    for r in rows:
        print("  ".join(str(c).rjust(w) for c, w in zip(r, widths)))


def label(d):
    return d["name"] or "?"


def print_top(rows):
    print_table(["va", "calls", "self_ms", "self%", "incl_ms", "avg_us", "max_us",
                 "module", "name"],
                [[d["va"], d["calls"], ms(d["self_ns"]), f"{d['self_pct']:.1f}",
                  ms(d["incl_ns"]), us(d["avg_ns"]), us(d["max_ns"]), d["module"] or "",
                  label(d)] for d in rows])


def print_diff(rows):
    print_table(["va", "calls_a", "calls_b", "self_a_ms", "self_b_ms", "delta_ms", "name"],
                [[d["va"], d["calls_a"], d["calls_b"], ms(d["self_a_ns"]), ms(d["self_b_ns"]),
                  ms(d["self_delta_ns"]), label(d) + (f" (only {d['only']})" if d["only"] else "")]
                 for d in rows])


def print_todo(rows):
    print_table(["#", "va", "calls", "self_ms", "self%", "score", "module", "callers"],
                [[i + 1, d["va"], d["calls"], ms(d["self_ns"]), f"{d['self_pct']:.1f}",
                  f"{d['score']:.3g}", d["module"] or "", " ".join(d["callers"])]
                 for i, d in enumerate(rows)])


def emit(rows, as_json, printer):
    if as_json:
        print(json.dumps(rows, indent=1))
    else:
        printer(rows)


# ---- command line -------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("import", help="add a profile.json dump as a run")
    p.add_argument("dump")
    p.add_argument("--db", required=True)
    p.add_argument("--label")
    p.add_argument("--names", action="append", help="JSON with function names (repeatable)")
    p.add_argument("--modules", help='JSON {"function_index": {"0x...": "module"}}')

    p = sub.add_parser("top", help="hottest functions of a run")
    p.add_argument("--db", required=True)
    p.add_argument("--by", choices=sorted(ORDER), default="self")
    p.add_argument("--unnamed", action="store_true")
    p.add_argument("--module")
    p.add_argument("--run", type=int)
    p.add_argument("-n", type=int, default=50)
    p.add_argument("--json", action="store_true")

    p = sub.add_parser("diff", help="what changed between two runs")
    p.add_argument("--db", required=True)
    p.add_argument("--run", type=int, action="append", required=True)
    p.add_argument("-n", type=int, default=50)
    p.add_argument("--json", action="store_true")

    p = sub.add_parser("todo", help="unnamed functions by calls x self time")
    p.add_argument("--db", required=True)
    p.add_argument("--run", type=int)
    p.add_argument("-n", type=int, default=50)
    p.add_argument("--json", action="store_true")

    p = sub.add_parser("names", help="update names and modules")
    p.add_argument("--db", required=True)
    p.add_argument("--names", action="append")
    p.add_argument("--modules")

    args = ap.parse_args(argv)
    db = open_db(args.db)
    try:
        if args.cmd == "import":
            run, n = import_dump(db, args.dump, args.label)
            changed = apply_names(db, load_names(args.names), load_modules(args.modules))
            db.commit()
            print(f"run {run}: {n} functions from {os.path.basename(args.dump)}"
                  + (f", {changed} name/module updates" if changed else ""))
        elif args.cmd == "names":
            changed = apply_names(db, load_names(args.names), load_modules(args.modules))
            db.commit()
            print(f"{changed} name/module updates")
        elif args.cmd == "top":
            rows = top(db, args.by, args.run, args.unnamed, args.module, args.n)
            emit(rows, args.json, print_top)
        elif args.cmd == "diff":
            if len(args.run) != 2:
                ap.error("diff takes exactly two --run")
            rows = diff(db, args.run[0], args.run[1], args.n)
            emit(rows, args.json, print_diff)
        elif args.cmd == "todo":
            rows = todo(db, args.run, args.n)
            emit(rows, args.json, print_todo)
    except (ValueError, OSError) as e:
        print(f"xprofile: {e}", file=sys.stderr)
        return 1
    finally:
        db.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
