"""
Translate a title and optimise the generated C, in one command.

    py -3 -m tools.recomp.optimize default.xbe --profile pc --all --split 250 \\
        --disasm-dir D --func-id-dir F --abi-dir A --gen-dir OUT -o SUMMARY_DIR

This runs tools.recomp in this process, then the passes of the profile, in the
one order they work in. The XBE comes first. Every option this command does not
know goes to tools.recomp unchanged, so its --help lists the rest. tools.recomp
on its own stays what it is.

    pass          what it does                                     pc    xp
    c_forms       shorter C for general forms (32-bit division)    yes   yes
    mmio_access   accesses that reach device registers, for the    if a list
                  functions of --mmio-functions                    is given
    reg_cache     guest registers in locals between calls          yes   yes
    dispatch_hash guest address to function by a hash, not by a    yes   yes
                  table as large as the code
    host_sse      guest SSE registers in host SSE registers        no    yes
    x87_locals    x87 stack slots in locals; --leaf replacements   yes   yes
    sse_forms     the shorter SSE1 forms                           no    yes
    reg_liveness  copies of registers nobody reads, out            yes   yes

`pc` is for a 64-bit host, `xp` for a 32-bit one with SSE1 and few registers.
host_sse is not in `pc`: with it a title was slower there than without.
--without NAME,NAME leaves passes out. The late passes work on what reg_cache
writes, and sse_forms on what host_sse writes, so they go with them.

What only the title knows stays an argument: --mmio-functions, --leaf,
--manual (its C files that refer to lifted functions; give it without a file
when there are none) and --no-sse-through-pointers.

The output directory belongs to this command. It translates into a new
directory beside it and then copies over the files that changed, so an
unchanged file keeps its time and is not compiled again. optimize-manifest.json
lists the files; it is taken away before the first one is touched and written
back after the last, so a tree without it is not finished. --check says whether
the tree is finished and still what this command line would give, and changes
nothing.
"""
import argparse
import contextlib
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

PASSES = ("c_forms", "mmio_access", "reg_cache", "dispatch_hash",
          "host_sse", "x87_locals", "sse_forms", "reg_liveness")
LATE = ("host_sse", "x87_locals", "sse_forms", "reg_liveness")
PROFILES = {
    "pc": ("c_forms", "mmio_access", "reg_cache", "dispatch_hash", "x87_locals", "reg_liveness"),
    "xp": PASSES,
}
NEEDS = {
    "host_sse": ("reg_cache",),
    "x87_locals": ("reg_cache",),
    "sse_forms": ("reg_cache", "host_sse"),
    "reg_liveness": ("reg_cache",),
}

MANIFEST = "optimize-manifest.json"
PARTIAL = "optimize-manifest.partial.json"
REPORT = "optimize-report.json"
FORMAT = 1

# What tools.recomp writes: the files of a tree made before there was a manifest.
LIFTER_FILES = re.compile(r"recomp_(?:\d+|dispatch|stubs_unresolved)\.c|recomp_(?:funcs|types|opt\w*)\.h")

ROOT = Path(__file__).resolve().parents[2]
RUNTIME = ROOT / "templates" / "runtime"


class Refused(Exception):
    """The command line or the output directory cannot be used as it is."""


def _parser():
    # No abbreviations: a shortened option of tools.recomp must not match here.
    ap = argparse.ArgumentParser(
        prog="tools.recomp.optimize", allow_abbrev=False,
        description=__doc__.strip().splitlines()[0],
        epilog="Every other option goes to tools.recomp.")
    ap.add_argument("xbe", help="the title's default.xbe; the first argument")
    ap.add_argument("--profile", required=True, choices=sorted(PROFILES))
    ap.add_argument("--gen-dir", required=True, help="directory of the generated code; belongs to this command")
    ap.add_argument("--split", type=int, required=True, metavar="N", help="functions in each file")
    ap.add_argument("--without", default="", metavar="NAMES",
                    help="passes to leave out, comma separated: " + ", ".join(PASSES))
    ap.add_argument("--replace", action="store_true",
                    help="take over an output directory this command did not make: the files "
                         "tools.recomp writes are replaced, others stay")
    ap.add_argument("--check", action="store_true",
                    help="only say whether the tree is finished and up to date (exit code 0) or not (1)")
    ap.add_argument("--mmio-functions", metavar="FILE", help="as for tools.recomp")
    ap.add_argument("--leaf", metavar="FILE", help="header with inline replacements of leaf functions (x87_locals)")
    ap.add_argument("--manual", nargs="*", metavar="FILE",
                    help="the title's C files that refer to lifted functions (sse_forms, reg_liveness)")
    ap.add_argument("--no-sse-through-pointers", action="store_true", help="as for reg_liveness")
    # Known to tools.recomp too: read here for the checks below, then passed on.
    ap.add_argument("-o", "--output-dir", metavar="DIR", help="directory of the summary")
    ap.add_argument("--split-functions", type=int, default=0, metavar="LINES")
    ap.add_argument("--icall-sites", metavar="FILE")
    for name in ("--disasm-dir", "--func-id-dir", "--abi-dir", "--functions", "--labels", "--identified", "--abi"):
        ap.add_argument(name)
    return ap


def parse(argv):
    """(arguments, passes to run, the rest for tools.recomp), or Refused."""
    if argv and argv[0].startswith("-") and argv[0] not in ("-h", "--help"):
        raise Refused("the XBE comes first, before the options")
    args, rest = _parser().parse_known_args(argv)
    if args.split < 1:
        raise Refused("--split must be at least 1: the passes work on numbered files")
    for bad in ("--reg-cache", "-f", "--function", "--list-categories", "--header"):
        if any(r == bad or r.startswith(bad + "=") for r in rest):
            raise Refused(bad + (": the profile decides that" if bad == "--reg-cache"
                                 else " writes no tree; use tools.recomp for it"))
    without = {w for w in args.without.split(",") if w}
    if without - set(PASSES):
        raise Refused("unknown pass: " + ", ".join(sorted(without - set(PASSES))))
    passes = [p for p in PROFILES[args.profile] if p not in without]
    if not args.mmio_functions and "mmio_access" in passes:
        passes.remove("mmio_access")
    for p in passes:
        missing = [n for n in NEEDS.get(p, ()) if n not in passes]
        if missing:
            raise Refused("%s works on what %s writes: leave both out or neither" % (p, " and ".join(missing)))
    if args.split_functions and "reg_cache" in passes:
        raise Refused("--split-functions: the functions it cuts out do not see the registers reg_cache "
                      "keeps in locals; add --without with reg_cache and the passes that need it")
    if args.leaf and "x87_locals" not in passes:
        raise Refused("--leaf is for x87_locals, which does not run")
    if args.manual is None and {"sse_forms", "reg_liveness"} & set(passes):
        raise Refused("--manual is missing: a function the title's own C calls must keep its registers. "
                      "Name the C files, or give --manual alone when there are none")
    return args, passes, rest


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _sha_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def _tools_hash():
    """The translator, the passes and the runtime headers, as one hash."""
    h = hashlib.sha256()
    here = Path(__file__).resolve().parent
    for path in sorted(here.glob("*.py")) + sorted(RUNTIME.glob("recomp_*.h")):
        if not path.name.startswith("test_"):
            h.update(path.name.encode() + b"\0" + path.read_bytes().replace(b"\r\n", b"\n") + b"\0")
    return h.hexdigest()


def _input_files(args, rest):
    """[(role, path)] of every file the tree is made from."""
    from . import __main__ as lifter
    with contextlib.redirect_stderr(io.StringIO()):     # tools.recomp says it again
        data = lifter.find_data_files(
            disasm_dir=args.disasm_dir, func_id_dir=args.func_id_dir, abi_dir=args.abi_dir,
            overrides={k: getattr(args, k) for k in ("functions", "labels", "identified", "abi")})
    icall = args.icall_sites or str(Path(__file__).resolve().parent / "output" / "icall_sites.json")
    found = [("xbe", args.xbe)] + sorted(data.items()) + [
        ("icall_sites", icall), ("mmio_functions", args.mmio_functions), ("leaf", args.leaf)]
    found += [("manual", m) for m in args.manual or ()]
    for r in rest:
        value = r.split("=", 1)[1] if r.startswith("--") and "=" in r else r
        if os.path.isfile(value):
            found.append(("option", value))
    return [(role, p) for role, p in found if p and os.path.isfile(p)]


def fingerprint(args, passes, rest):
    """What the tree depends on, without a path in it."""
    files = _input_files(args, rest)
    named = {p for role, p in files if role == "option"}
    options = []
    for r in rest:
        head, eq, value = r.partition("=")
        if r in named:
            r = "<file>"
        elif eq and value in named:
            r = head + "=<file>"
        options.append(r)
    return {
        "profile": args.profile,
        "passes": list(passes),
        "options": options + ["split=%d" % args.split, "split_functions=%d" % args.split_functions,
                              "sse_through_pointers=%s" % (not args.no_sse_through_pointers)],
        "inputs": [[role, _sha_file(p)] for role, p in files],
        "tools": _tools_hash(),
    }


def _check_places(args, rest):
    gen = Path(args.gen_dir).resolve()
    for role, path in _input_files(args, rest):
        if gen in Path(path).resolve().parents:
            raise Refused("an input is inside the output directory: " + role)
    if args.output_dir:
        out = Path(args.output_dir).resolve()
        if out == gen or gen in out.parents:
            raise Refused("the summary directory (-o) is inside the output directory")


def _translator(passes, mmio, report):
    """BatchTranslator with the passes that work inside the translation."""
    from . import c_forms, dispatch_hash, mmio_access, reg_cache, translator
    base = translator.BatchTranslator
    for cls, name in ((translator.FunctionTranslator, "translate_function"), (base, "record_pass"),
                      (base, "_write_dispatch_table")):
        if not hasattr(cls, name):
            raise RuntimeError("tools.recomp has no %s.%s: this command does not fit it" % (cls.__name__, name))
    if "c_forms" in passes:
        report["c_forms"] = {"division": 0, "division left": 0}
    if "mmio_access" in passes:
        report["mmio_access"] = {"listed": len(mmio), "functions": 0}
    if "reg_cache" in passes:
        report["reg_cache"] = {}

    def body(start, code):
        """The passes over one function's C; an entry into its middle has the function's own address."""
        if "c_forms" in passes:
            code = c_forms.rewrite(code, report["c_forms"])
        if "mmio_access" in passes and start in mmio:
            report["mmio_access"]["functions"] += 1
            code = mmio_access.rewrite_mmio_accesses(code)
        return code

    class Optimising(base):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, **kwargs)
            plain = self.translator.translate_function

            def translate(start, *more, **named):
                code = plain(start, *more, **named)
                return body(start, code) if code else code
            self.translator.translate_function = translate
            if "reg_cache" in passes:
                self.record_pass = lambda code: reg_cache.cache_function(code, report["reg_cache"])

        def _write_dispatch_table(self, entries, output_path, header_name):
            if "dispatch_hash" not in passes:
                return super()._write_dispatch_table(entries, output_path, header_name)
            translator.write_if_changed(
                output_path, dispatch_hash.dispatch_source(entries, header_name, self.title))

    return Optimising


def _define_in_chunks(target, name):
    """#define name in every numbered file, before its first #include."""
    mark = "#define RECOMP_GENERATED_CODE\n"
    for path in sorted(target.iterdir()):
        if re.fullmatch(r"recomp_\d+\.c", path.name):
            text = path.read_text(encoding="utf-8")
            if mark not in text:
                raise RuntimeError("no %s in %s" % (mark.strip(), path.name))
            path.write_text(text.replace(mark, mark + "#define %s\n" % name, 1), encoding="utf-8")


def _sign(target, profile):
    """Name the profile in every C file, before its first #include, for the check in recomp_opt_mem.h."""
    mark = re.compile(rb"^#define RECOMP_(?:GENERATED_CODE|DISPATCH_H)(\r?\n)", re.M)
    for path in sorted(target.glob("*.c")):
        text = path.read_bytes()        # line ends stay as they are
        found = mark.search(text)
        if not found or b"#include" in text[:found.start()]:
            raise RuntimeError("%s does not say what it is before its first #include" % path.name)
        line = b"#define RECOMP_OPTIMIZE_" + profile.upper().encode() + found.group(1)
        path.write_bytes(text[:found.end()] + line + text[found.end():])


def _run_lifter(args, passes, rest, target, report):
    from . import __main__ as lifter
    argv = [args.xbe, "--split", str(args.split), "--gen-dir", str(target)]
    for name in ("output_dir", "disasm_dir", "func_id_dir", "abi_dir", "functions", "labels", "identified",
                 "abi", "icall_sites"):
        if getattr(args, name):
            argv += ["--" + name.replace("_", "-"), getattr(args, name)]
    if args.split_functions:
        argv += ["--split-functions", str(args.split_functions)]
    mmio = lifter._load_addrs(args.mmio_functions) if "mmio_access" in passes else set()
    plain = lifter.BatchTranslator
    lifter.BatchTranslator = _translator(passes, mmio, report)
    try:
        _call(lifter.main, "tools.recomp", argv + rest)
    finally:
        lifter.BatchTranslator = plain
    if not (target / "recomp_funcs.h").is_file():
        raise Refused("tools.recomp wrote no tree with these options")
    if "reg_cache" in passes:
        _define_in_chunks(target, "RECOMP_REG_CACHE")


def _call(main, name, argv):
    """A module's main() with its own command line."""
    saved = sys.argv
    sys.argv = [name] + [str(a) for a in argv]
    try:
        main()
    finally:
        sys.argv = saved


def _run_late(name, args, target):
    """One of the passes over the finished tree. Returns the lines it printed."""
    from . import host_sse, reg_liveness, sse_forms, x87_locals
    module = {"host_sse": host_sse, "x87_locals": x87_locals,
              "sse_forms": sse_forms, "reg_liveness": reg_liveness}[name]
    argv = ["--gen", target]
    if name == "x87_locals" and args.leaf:
        argv += ["--leaf", args.leaf]
    if name in ("sse_forms", "reg_liveness"):
        if args.no_sse_through_pointers:
            argv += ["--no-sse-through-pointers"]
        argv += ["--image", args.xbe, "--manual"] + list(args.manual or ())
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        _call(module.main, name, argv)
    return out.getvalue().splitlines()


def generate(args, passes, rest, target):
    """The whole tree into target, a new directory."""
    report = {}
    _run_lifter(args, passes, rest, target, report)
    for name, counts in report.items():
        print("%s: %s" % (name, counts), file=sys.stderr)
    for name in LATE:
        if name not in passes:
            continue
        print("%s ..." % name, file=sys.stderr)
        report[name] = _run_late(name, args, target)
        for line in report[name]:
            print("  " + line, file=sys.stderr)
        if name == "sse_forms":
            # The headers as the runtime has them, not as the translator rewrote them.
            for header in RUNTIME.glob("recomp_*.h"):
                shutil.copyfile(header, target / header.name)
    if args.profile == "xp":        # a build with XBOXRECOMP_PRESET=xp takes no other code
        _sign(target, args.profile)
    _write_json(target / REPORT, {"profile": args.profile, "passes": list(passes), "done": report})


def _write_json(path, value):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(value, f, indent=1)
        f.write("\n")


def _read_json(path):
    try:
        with open(path, encoding="utf-8") as f:
            value = json.load(f)
    except (OSError, ValueError):
        return None
    return value if isinstance(value, dict) and value.get("format") == FORMAT else None


def owned_files(gen, replace):
    """Names of the files in gen that are this command's, or Refused."""
    gen = Path(gen)
    if not gen.exists():
        return set()
    owned = set()
    known = False
    for name in (MANIFEST, PARTIAL):
        m = _read_json(gen / name)
        if m:
            known = True
            owned |= set(m["files"])
    here = {p.name for p in gen.iterdir()}
    if not known:
        lifted = {n for n in here if LIFTER_FILES.fullmatch(n)}
        if lifted and not replace:
            raise Refused("the output directory holds generated files but no %s; --replace takes it over" % MANIFEST)
        owned |= lifted
    return owned & here


def publish(staging, gen, owned, what):
    """Make gen hold the files of staging. Returns (written, unchanged, removed)."""
    staging, gen = Path(staging), Path(gen)
    new = {p.name: _sha_file(p) for p in sorted(staging.iterdir())}
    foreign = sorted(n for n in new if (gen / n).exists() and n not in owned)
    if foreign:
        raise Refused("the output directory has files of the same name that are not this command's: "
                      + ", ".join(foreign[:5]))
    gen.mkdir(parents=True, exist_ok=True)
    # From here to the last line the tree is not finished, and says whose the files are.
    _write_json(gen / PARTIAL, {"format": FORMAT, "files": {n: "" for n in sorted(owned | set(new))}})
    (gen / MANIFEST).unlink(missing_ok=True)
    written = 0
    for name, digest in new.items():
        dst = gen / name
        if not dst.is_file() or _sha_file(dst) != digest:
            shutil.copyfile(staging / name, dst)
            written += 1
    gone = sorted(owned - set(new))
    for name in gone:
        (gen / name).unlink(missing_ok=True)
    _write_json(gen / (MANIFEST + ".tmp"), {"format": FORMAT, "files": new, "made_from": what})
    os.replace(gen / (MANIFEST + ".tmp"), gen / MANIFEST)
    (gen / PARTIAL).unlink(missing_ok=True)
    return written, len(new) - written, len(gone)


def check(gen, what):
    """Why the tree is not what `what` gives; [] when it is."""
    gen = Path(gen)
    m = _read_json(gen / MANIFEST)
    if (gen / PARTIAL).exists() or not m:
        return ["not finished"]
    why = []
    for name, digest in m["files"].items():
        path = gen / name
        if not path.is_file():
            why.append("missing: " + name)
        elif _sha_file(path) != digest:
            why.append("changed: " + name)
    extra = sorted(p.name for p in gen.iterdir() if p.name not in m["files"] and LIFTER_FILES.fullmatch(p.name))
    why += ["not of this tree: " + n for n in extra]
    for key, value in what.items():
        if m.get("made_from", {}).get(key) != value:
            why.append("made with other " + key)
    return why


def _fix_summary(args, staging):
    """The summary names the files where they end up, not where they were made."""
    if not args.output_dir:
        return
    path = Path(args.output_dir) / "summary.json"
    try:
        stats = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return
    stats["files"] = [os.path.join(args.gen_dir, os.path.basename(f)) if Path(f).parent == Path(staging) else f
                      for f in stats.get("files", [])]
    path.write_text(json.dumps(stats, indent=2), encoding="utf-8")


def run(argv):
    args, passes, rest = parse(argv)
    _check_places(args, rest)
    what = fingerprint(args, passes, rest)
    if args.check:
        why = check(args.gen_dir, what)
        for line in why[:20]:
            print(line)
        print("up to date" if not why else "%d reasons to generate again" % len(why))
        return 1 if why else 0
    gen = Path(args.gen_dir).resolve()
    owned = owned_files(gen, args.replace)      # before the work, not after it
    gen.parent.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix=gen.name + ".staging-", dir=gen.parent))
    try:
        generate(args, passes, rest, staging)
        written, same, gone = publish(staging, gen, owned, what)
        _fix_summary(args, staging)
    finally:
        shutil.rmtree(staging, ignore_errors=True)
    print("%s: %d files written, %d unchanged, %d removed" % (args.profile, written, same, gone))
    return 0


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    # Sets of strings are walked on the way to the output: one hash seed, the
    # same C from the same title every time.
    if os.environ.get("PYTHONHASHSEED") != "0":
        env = dict(os.environ, PYTHONHASHSEED="0")
        return subprocess.run([sys.executable, "-m", "tools.recomp.optimize"] + list(argv), env=env).returncode
    try:
        return run(argv)
    except Refused as e:
        print("error: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
