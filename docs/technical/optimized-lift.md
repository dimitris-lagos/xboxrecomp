# The optimised lift

`tools.recomp` writes C that follows the original instruction by instruction.
`tools.recomp.optimize` runs it and then rewrites that C into a form the host's
compiler does more with. The program does the same; it costs less processor
time. The two commands take the same options, so a project changes one line:

```bash
py -3 -m tools.recomp.optimize game_files/default.xbe --profile pc --all --split 250 \
    --gen-dir ../mygame/src/recomp/gen --manual ../mygame/src/*.c
```

| Profile | Host | Build |
|---|---|---|
| `pc` | 64-bit | as always |
| `xp` | 32-bit Windows XP, a processor with SSE1 | `-A Win32 -DXBOXRECOMP_PRESET=xp -DXBOXRECOMP_XP_THUNKS_OBJ=<YY_Thunks_for_WinXP.obj>`, in a new build directory |

`--manual` names the project's own C files. A function they call must keep its
registers as they were, and the passes find those by reading the files. Give it
without a file when there are none. In a shell that does not expand `*`, name
the files.

`py -3 -m tools.recomp.optimize --help` and the top of
`tools/recomp/optimize.py` say what each pass does, how to leave one out
(`--without`) and what the output directory holds.

A build with `XBOXRECOMP_PRESET=xp` stops with an error at code of another
profile, which can hold instructions such a processor does not have.

## Where it lives

Almost all of it is in files of its own, which keeps a rebase on upstream cheap:

- `tools/recomp/optimize.py` and one file for each pass. In `translator.py`
  there is one hook, `record_pass`, and the copy of the headers below.
- `templates/runtime/recomp_opt*.h`, which `recomp_types.h` includes in five
  places. A function of `recomp_types.h` that has a cheaper version stays as it
  is under another name, which `recomp_opt_names.h` gives it. The cheaper one
  has the name itself, because a compiler's profile is kept by function name.
- `cmake/xboxrecomp_port.cmake`, with two lines in `CMakeLists.txt`.

One change stays in `lifter.py`, and plain `tools.recomp` has it too: a jump
table with more than four targets, indexed by a register alone, becomes a C
`switch` instead of a chain of comparisons.
