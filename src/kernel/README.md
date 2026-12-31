# xbox_kernel — Xbox Kernel Replacement Layer

Replaces all 371 Xbox kernel exports (347 function ordinals + 24 data exports) with Win32 equivalents. This is the foundation layer that every recompiled game needs — it provides memory layout, file I/O, threading, synchronization, and hardware abstraction.

All 371 ordinals are routed: every export now has either a per-ordinal `bridge_*` wrapper (real implementation or a documented stub) or a kernel data export entry. Verified by `tools/kernel_audit/test_bridge_ordinals.py`, which cross-checks routing, argument sizes, and data exports against the reference export table.

## Files

| File | LOC | Purpose |
|------|-----|---------|
| `kernel.h` | 829 | Master public header — all types, constants, and function prototypes |
| `xbox_memory_layout.h` | 204 | Memory layout constants and API |
| `xbox_memory_layout.c` | 534 | Memory mapping (CreateFileMapping + 28 mirror views) |
| `kernel_bridge.c` | 8,390 | Core dispatcher — thunk table, ICALL resolution, all 371 per-ordinal bridges, kernel data exports |
| `kernel_file.c` | 834 | File I/O — NtCreateFile, NtReadFile, path translation |
| `kernel_thread.c` | 344 | Threading — PsCreateSystemThreadEx, thread priorities |
| `kernel_sync.c` | 547 | Synchronization — events, semaphores, mutexes, critical sections |
| `kernel_memory.c` | 323 | Memory allocation — MmAllocateContiguousMemory, page alloc |
| `kernel_rtl.c` | 334 | Runtime library — string ops, memory copy, ANSI/Unicode conversion |
| `kernel_hal.c` | 453 | Hardware abstraction — PCI, timers, DPC, IRQLs |
| `kernel_crypto.c` | 409 | Cryptography — SHA1, RC4, HMAC |
| `kernel_keys.c` | 460 | Console keys - key file behind XboxHDKey, XboxSignatureKey and the alternate keys |
| `kernel_thunks.c` | 414 | Thunk layer for recompiled code → kernel dispatch |
| `recomp_fiber.c` | 360 | Guest stack switches (XAPI fibers) on host fibers |
| `recomp_profile.c` | 870 | Per-function timing profile (`-DRECOMP_PROFILE`) |
| `recomp_debug_view.c` | 739 | Debug window text — linker-map symbols, guest names, kernel export names, the formatter |
| `recomp_debug_window.c` | 367 | Live debug window (`RECOMP_DEBUG_WINDOW=1`, Windows) |
| `kernel_ob.c` | 126 | Object manager — handle table, reference counting |
| `kernel_io.c` | 242 | Device I/O control |
| `kernel_path.c` | 199 | Xbox path parsing (`\Device\CdRom0\` → Windows path) |
| `kernel_pool.c` | 49 | Pool memory allocator |
| `kernel_xbox.c` | 121 | Misc Xbox APIs (XeLoadSection, etc.) |

## Memory Layout

The Xbox has 64 MB of unified RAM. We reproduce the exact address layout using `CreateFileMapping` + `MapViewOfFileEx`:

```
Xbox VA Range          Purpose                  Size
─────────────────────────────────────────────────────
0x00010000-0x00010BCC  XBE header               ~3 KB
0x00011000-0x002BBFFF  .text (code)             2.73 MB
0x0036B7C0-0x003B2363  .rdata (constants)       283 KB
0x003B2360-0x0076FFFF  .data (globals + BSS)    3.8 MB
R+0x00000              RW data copy             256 KB
R+0x40000              Kernel data exports      128 KB
R+0x60000              TLS area                 64 KB
R+0x80000              Stack (8 MB, grows down) 8 MB
R+0x880000-0x03FFFFFF  Heap (bump allocator)    rest of RAM
```

`R` is the toolkit region base, `g_xbox_region_base`: the first 64 KB
boundary above the highest loaded section, and never below `0x00700000`.
An image that ends below `0x00700000` gets the addresses above
(`R = 0x00700000`, kernel data at `0x00740000`). A larger image moves the
whole region above it. The stack shrinks, down to 1 MB, when a full 8 MB
would leave less than 16 MB of heap.

### Why CreateFileMapping?

The Xbox has **mirror regions** — the same physical memory appears at multiple virtual addresses (26-bit address bus wrapping). `CreateFileMapping` gives us true aliases where writes through one address are instantly visible at all mirrors. `VirtualAlloc` would give separate copies.

We create 28 mirror views covering 1.75 GB of address space:

```c
// The core mapping
HANDLE h = CreateFileMapping(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 64*1024*1024, NULL);

// Primary view at Xbox base (0x10000000 on host)
MapViewOfFileEx(h, FILE_MAP_ALL_ACCESS, 0, 0, XBOX_TOTAL_RAM, target_base);

// Mirror views every 64 MB
for (int i = 1; i < 28; i++)
    MapViewOfFileEx(h, FILE_MAP_ALL_ACCESS, 0, 0, XBOX_TOTAL_RAM, target_base + i * 64MB);
```

### Global State

```c
// Defined in xbox_memory_layout.c, used everywhere
extern ptrdiff_t g_xbox_mem_offset;  // Add to Xbox VA → get native pointer

// Simulated x86 registers (the register model)
extern uint32_t g_eax, g_ecx, g_edx, g_esp;  // Volatile
extern uint32_t g_ebx, g_esi, g_edi;          // Callee-saved
extern uint32_t g_seh_ebp;                     // SEH frame pointer
```

### API

```c
// Initialize — call FIRST before anything else
BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size);
void xbox_MemoryLayoutShutdown(void);

// Query
void     *xbox_GetMemoryBase(void);    // Native pointer to Xbox VA 0
ptrdiff_t xbox_GetMemoryOffset(void);  // g_xbox_mem_offset value
BOOL      xbox_IsXboxAddress(uintptr_t address);
HANDLE    xbox_GetMappingHandle(void); // For creating additional mirror views

// Heap (bump allocator, no free)
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);
void     xbox_HeapFree(uint32_t xbox_va);  // No-op currently
```

### Customizing for Your Game

Edit `xbox_memory_layout.h` to match your XBE's section layout:

```c
#define XBOX_TEXT_VA       0x00011000   // From XBE section headers
#define XBOX_TEXT_SIZE     2863616      // .text section size
#define XBOX_RDATA_VA      0x0036B7C0   // .rdata section
// ... etc
```

The `xbe_parser` tool outputs these values for any XBE.

## Kernel Thunk Table

The Xbox kernel exposes functions via ordinal numbers. Games import them through a thunk table at a fixed address. We reproduce this:

```c
// The thunk table lives at the same Xbox VA as the original
#define XBOX_KERNEL_THUNK_TABLE_BASE  0x0036B7C0
#define XBOX_KERNEL_THUNK_TABLE_SIZE  147

// Each entry maps ordinal → function pointer (as synthetic VA)
extern ULONG_PTR xbox_kernel_thunk_table[147];
```

### Initialization

```c
xbox_kernel_init();         // Populate thunk table with ordinal → function mappings
xbox_kernel_bridge_init();  // Write thunk entries into Xbox memory, set up kernel data area
```

### Kernel Data Exports

Some kernel ordinals are data exports (not functions). We allocate a kernel data area:

```c
#define XBOX_KERNEL_DATA_BASE  (g_xbox_region_base + XBOX_REGION_KDATA_OFF)  /* 0x00740000 for a small image */

// Offsets within the data area
#define KDATA_HARDWARE_INFO     0x000  // XBOX_HARDWARE_INFO struct
#define KDATA_KRNL_VERSION      0x010  // XBOX_KRNL_VERSION struct
#define KDATA_TICK_COUNT        0x020  // KeTickCount (updated by timer)
#define KDATA_HD_KEY            0x030  // XboxHDKey (16 bytes)
#define KDATA_EEPROM_KEY        0x050  // XboxEEPROMKey (16 bytes)
// ... more at documented offsets
```

### Console Keys

XAPI signs save games with HMAC-SHA1 keyed from the `XboxSignatureKey`,
`XboxAlternateSignatureKeys` and `XboxHDKey` data exports. They are zeros
unless the runtime is given the keys of a console, so a title's signatures
match no console's. `kernel_keys.c` fills them from a local text file during
`xbox_kernel_bridge_init()`, before the title's entry point:

- `RECOMP_XBOX_KEYS=<file>` names the file, and only the variable does: there
  is no default location, so the keys never sit inside a save tree a player
  might copy and share.
- One `name = 32 hex digits` per line, `#` starts a comment, names are not
  case sensitive:

  ```
  XboxCertificateKey = <32 hex digits>
  XboxHDKey          = <32 hex digits>
  # XboxSignatureKey = <32 hex digits>   (optional, used instead of the derivation)
  ```

- `XboxHDKey` is copied as given. `XboxSignatureKey` and each of the 16
  `XboxAlternateSignatureKeys` are `HMAC-SHA1(XboxCertificateKey, field)`
  truncated to 16 bytes, where `field` is the matching key field of the loaded
  XBE's certificate.
- The values are yours: the toolkit contains none and cannot obtain them. Keep
  the file out of your project and out of anything you share.
- Nothing from the file is logged. A loaded key is named only by the first 8 hex
  digits of its SHA-256, a rejected line only by its number and the reason, and
  the file's path not at all. A missing, empty or unreadable file leaves the
  exports zero, as before, and prints one notice.

## File I/O

Xbox file I/O uses NT-style APIs (NtCreateFile, NtReadFile). We translate Xbox paths to Windows:

```
Xbox Path                    → Windows Path
───────────────────────────────────────────────
\Device\CdRom0\Data\foo.dat → <game_dir>\Data\foo.dat
D:\Data\foo.dat              → <game_dir>\Data\foo.dat
T:\save.dat                  → <save_dir>\TitleData\save.dat
Z:\cache.dat                 → <cache_dir>\Partition5\cache.dat
\Device\Harddisk0\Partition4\x.cab → <cache_dir>\Partition4\x.cab
```

### Path Setup

```c
// Call early — before game tries to open files
xbox_path_init("Burnout 3 Takedown", "saves");
```

`save_dir` defaults to `$XDG_DATA_HOME/xboxrecomp` (POSIX) or
`%LOCALAPPDATA%\xboxrecomp` (Windows). The title's own saves,
`\Device\Harddisk0\Partition1\UDATA` and `...\TDATA` (where XAPI maps U: and T:),
go to `<save_dir>/UDATA` and `<save_dir>/TDATA`, and its scratch, `...\CACHE`,
to `<save_dir>/TitleCache`, which keeps the cache a title writes out of the
game dir. It is not `CACHE`: the cache partitions already use
`<save_dir>/Cache`, which is the same folder on a case-insensitive host.
`RECOMP_SAVE_DIR=<dir>` moves just those three under `<dir>` (created if
missing; absolute, and under Wine a DOS path such as `Z:\home\me\run\save`),
so a scripted run can start from an empty save without touching the rest of
the save dir.

The cache partitions, `\Device\Harddisk0\Partition3` to `Partition5` (X:, Y:
and Z: on the console; the utility drives XAPI mounts for a title), get one
folder each, `<cache_dir>/Partition3` to `/Partition5`, as they are separate
volumes on the console: a title with two of them mounted (Forza Motorsport
puts Z: on Partition5 and its secondary utility drive N: on Partition4) must
not see one file through both, and formatting one must not empty the other.
`Z:` opened without a mount is Partition5. Their device images
(`PartitionN.img`, which hold the FATX header the title formats) stay in the
save dir. The cache root `<cache_dir>` is `<save_dir>/Cache` unless:

- `RECOMP_CACHE_DIR=<dir>` puts it elsewhere -- a fast drive, say. The saves
  do not move with it. Created if missing; absolute is best, and the folder
  must be below a drive root (`R:\xboxrecomp`, not `R:\`) for the volatile
  mode below.
- `RECOMP_CACHE_KEEP=1` (Windows; wins over `RECOMP_CACHE_VOLATILE`) keeps the cache
  partitions while they are whole: only after a run that ended in order, with no file
  still being written and no bad data reported; else they start empty. Files the title
  always has open for writing go into `RECOMP_CACHE_SCRATCH` (beginnings of names, `;`).
  See `cache_keep.h`; test: `tests/cache_keep`.
- `RECOMP_CACHE_VOLATILE=1` empties the cache partitions at every start and
  resets their images, so the title sees a first boot and installs its
  caches again, as if they were memory. Only `<cache_dir>/Partition3` to
  `/Partition5` are emptied: never the save dir, never `UDATA`, `TDATA` or
  `TitleCache`, never a link's target, and never at all when the cache root
  is empty, relative, a drive or share root, or inside one of the save trees
  (the mode is then off for the run and says so). On Windows the files the
  title creates there are `FILE_ATTRIBUTE_TEMPORARY`, so the OS keeps them
  in memory while it has room and writes them out only when it must; in a
  normal run they are written like any other file.

A build before this one kept every cache partition in `<save_dir>/Cache`
itself. Those files belong to no one partition, so they are not moved: the
title rebuilds its caches in the new folders, the runtime says once at start
that the old files are there, and deleting them reclaims the space.

## Threading

Xbox threads use `PsCreateSystemThreadEx` with NT-style parameters. We create Win32 threads with a wrapper that sets up the register context:

```c
// The kernel bridge creates a thread that:
// 1. Looks up the start routine via recomp_lookup()
// 2. Sets up ESP for the new thread
// 3. Calls the recompiled function
NTSTATUS xbox_PsCreateSystemThreadEx(
    PHANDLE ThreadHandle,
    ULONG   ThreadExtraSize,
    ULONG   KernelStackSize,
    ULONG   TlsDataSize,
    PULONG  ThreadId,
    PVOID   StartContext1,
    PVOID   StartContext2,
    BOOLEAN CreateSuspended,
    BOOLEAN DebuggerThread,
    PVOID   StartRoutine        // Xbox VA → resolved via recomp_lookup()
);
```

### Fibers (guest stack switches)

XAPI's fibers are statically linked into a title, so they are guest code,
and `SwitchToFiber` is a stack switch: it pushes ebp, esi, edi, ebx and the
SEH head, stores esp in the fiber it leaves, loads esp from the one it
enters, pops the same five and returns into whatever that stack holds. A
lifted `ret` cannot do that -- it returns to the C function that called the
switch, on the other fiber's guest stack -- so a new fiber's start routine
never runs and the title waits for it forever.

`recomp_fiber.c` switches the host stack with the guest one. Each guest stack
that is switched to runs on a host fiber (Windows fibers, `ucontext`
elsewhere), and a title replaces its `SwitchToFiber` in `recomp_manual.c`
with the original body, calling `recomp_fiber_switch()` where the original
loads esp:

```c
void sub_XXXXXXXX(void)                 /* the title's SwitchToFiber(lpFiber) */
{
    uint32_t to = MEM32(g_esp + 4), v;
    uint32_t td = /* XAPI's per-thread data, as the original computes it */;
    uint32_t cur = MEM32(td + 0xC);     /* the current fiber */

    PUSH32(g_esp, g_seh_ebp); PUSH32(g_esp, g_esi); PUSH32(g_esp, g_edi);
    PUSH32(g_esp, g_ebx);     PUSH32(g_esp, MEM32(XBOX_FS_BASE));
    MEM32(cur + 0xC) = g_esp;
    MEM32(td + 0xC) = to;
    if (!recomp_fiber_switch(MEM32(to + 0xC), first_run))
        MEM32(td + 0xC) = cur;          /* not made: the caller stays current */
    POP32(g_esp, v); MEM32(XBOX_FS_BASE) = v;
    POP32(g_esp, g_ebx); POP32(g_esp, g_edi); POP32(g_esp, g_esi);
    g_esp += 4 + 8;                     /* ebp (a lifted caller keeps its own), ret 4 */
}
```

- The calling context is suspended at its current guest esp, and the one
  suspended at `resume_esp` returns from its own `recomp_fiber_switch()`.
  Contexts are found by esp because that is what the guest keeps in a fiber.
- A stack nothing has run on yet (one `CreateFiber` only laid out) starts on
  a new host fiber with esp = `resume_esp` by calling `first_run`, which pops
  the five laid-out values and dispatches the return address below them:
  XAPI's fiber startup routine, which calls `start(GetFiberData())`.
- The integer registers and `g_ebp`/`g_seh_ebp` are saved per context; the
  x87 and SSE state is shared, as the console's switch leaves it.
- A context resumes only on the host thread it last ran on: compilers keep a
  thread-local's address (every guest register is one) in a register across
  a call, so code resumed on another thread would use the old thread's
  registers. Such a switch returns 0 and is reported; MSVC's `/GT` would
  lift the restriction at a cost to every register access.
- `recomp_fiber_release(lo, hi)` drops the contexts suspended inside a guest
  stack that is being freed; call it from the title's `DeleteFiber` (a
  `sub_X_gen` wrapper around the generated body) with the fiber's
  StackLimit and StackBase.

`CreateFiber`, `ConvertThreadToFiber` and `DeleteFiber` themselves stay
generated: they only fill in guest data. `tests/recomp_fiber` drives a
miniature XAPI written the way the lifter writes code.

## Live debug window

`RECOMP_DEBUG_WINDOW=1` opens a second, separate window (Windows only; other
hosts build it as a no-op) that shows, about once a second, what every
guest thread is doing while the title runs:

- frames presented, fps over the last refresh, and how long since the last
  frame; which host thread holds the guest CPU;
- for each registered guest thread: its tid and role, whether it is alive,
  what it is in (the innermost kernel call by name and ordinal, and for
  how long, or guest code), the nesting that led there
  (`PsCreateSystemThreadEx (255) > [guest] > KeWaitForSingleObject (159)`),
  and its host call stack: lifted functions as `sub_XXXXXXXX` (plus a name
  when one is known) on their own lines, the runtime frames between them
  folded onto one line;
- the fibers suspended in `recomp_fiber.c`, with the host stack each
  stopped on.

It reads the same thread registry as the state snapshots, which therefore
comes on when either `RECOMP_SNAPSHOT` or `RECOMP_DEBUG_WINDOW` is set; with
the window alone there is no watcher and no file. **Snapshot (F12)** in the
window asks for a snapshot file (`xbox_StateSnapshot("window")`, so only
with `RECOMP_SNAPSHOT` set), **Copy all** puts the text on the clipboard,
and **Pause** stops the refresh so a selection can be copied.

| Variable | Meaning |
|---|---|
| `RECOMP_DEBUG_WINDOW=1` | open the window |
| `RECOMP_DEBUG_WINDOW_MS=<ms>` | refresh period, at least 100 (default 1000) |
| `RECOMP_DEBUG_MAP=<file>` | the linker map; default `<exe>.map` beside the executable (link with `/MAP`) |
| `RECOMP_DEBUG_NAMES=<file>` | guest names, one flat JSON object: `{"0x00012345": "Name", ...}` |

Kernel export names come from the comments of the argument-size table in
`kernel_bridge.c` (`case 159: return 20;  /* KeWaitForSingleObject (5) */`),
which `CMakeLists.txt` turns into a table at configure time. The window has
its own thread, never registered, so the capture never suspends it; each
thread is suspended only while its state is copied into buffers allocated
when the window starts, and the text is built after it runs again. Unset,
it costs one `getenv`. `tests/debug_window` checks the map and names
parsing, the symbolization and the text of a live capture.

## Timing profile

`recomp_profile.c` times every call between lifted functions. It is a
build option, not a variable: with it, every call costs about 15 ns more,
and without it the code is not there at all (`RECOMP_ABI_CALL` is the plain
call, `recomp_profile.c` compiles to nothing). A game builds a separate
tree:

```
cmake -B build-profile -DRECOMP_PROFILE=ON
```

The option lives in the toolkit's `CMakeLists.txt` (and is declared in
`templates/new-game/CMakeLists.txt` so it shows up in the game's cache); it
defines `RECOMP_PROFILE` for the runtime and, through the `xboxrecomp`
target, for the game's generated code. A project that does not use the
template adds `RECOMP_PROFILE=1` to both itself.

What is hooked: `RECOMP_ABI_CALL`, which every direct call, every guarded
indirect arm and the dispatch of `RECOMP_ICALL*` and `RECOMP_ITAIL` go
through. A direct tail jump the lifter emits as a plain `sub_X(); return;`
is not a call there, so its time stays with the function that jumped.
`RECOMP_ABI_CHECK` and `RECOMP_CALL_PROFILE` wrap the timed call, so they
compose with it.

Per guest function: calls (entries), completed calls, inclusive min / max /
total and self (exclusive) total. The inclusive total counts the outermost
activation of a recursive function only, so it never exceeds the time the
function was on the stack. Per caller->callee pair: calls (caller 0 is code
that is not profiled: a thread's start, a fiber's first run). Times are TSC
ticks on x86 hosts (a monotonic clock elsewhere), converted at dump time
against the monotonic clock over the same interval.

- **Threads**: tables and shadow stack per host thread, through a
  thread-local, so the hot path takes no lock. A dump merges them without
  stopping anyone; a thread's numbers outlive it. Up to 256 threads; tables
  of 32768 functions and 65536 edges per thread, which drop and count
  newcomers when full (`RECOMP_PROFILE_FUNC_BITS`, `RECOMP_PROFILE_EDGE_BITS`,
  `RECOMP_PROFILE_DEPTH`, `RECOMP_PROFILE_THREADS` override at build time).
- **Fibers**: `recomp_fiber.c` gives each guest context its own shadow
  stack, swapped at the switch; the time a context spends suspended is taken
  out of its open calls. A return seen on another shadow stack, or with no
  open frame, is discarded and counted (`mismatched`).
- **Calls that never return** (a longjmp, a thread ending inside a call):
  the next return below them pops them (`unwound`); their time stays with
  the frame that resumed. Calls deeper than 1024 are counted (`too_deep`)
  but not timed.

| Variable | Meaning |
|---|---|
| `RECOMP_PROFILE_OUT=<dir>` | where `profile.json` goes (default `profile` in the working directory) |
| `RECOMP_PROFILE_EVERY_S=<s>` | periodic dump interval in seconds (default 30, 0 = off) |

Dumps: periodically, at exit (atexit; the windows' close via
`recomp_exit_hook_add`; `HalReturnToFirmware`; `KeBugCheck`) and on F12
(`recomp_snapshot_hook_add`: the key that asks for a state snapshot also
asks for a profile; F11 stays fullscreen). Each dump is written to
`profile.json.tmp` and renamed over `profile.json`, so a reader never sees a
partial file. The JSON holds the run (timestamp, elapsed time, pid, clock,
`tick_hz`, host module base, a build id from the PE header, the guest image
range), the drop counters, `functions` and `edges`; times are nanoseconds.

`tools/xprofile.py` keeps dumps in SQLite and queries them:

```
py -3 tools/xprofile.py import profile/profile.json --db prof.sqlite --label "menu"     [--names names.json] [--modules modules.json]
py -3 tools/xprofile.py top  --db prof.sqlite --by self -n 30 [--unnamed] [--module X]
py -3 tools/xprofile.py diff --db prof.sqlite --run 1 --run 2
py -3 tools/xprofile.py todo --db prof.sqlite -n 50 --json
py -3 tools/xprofile.py names --db prof.sqlite --names names.json
```

`tests/recomp_profile` checks counts and edges, nesting (inclusive minus
self is the callees' inclusive), recursion, a longjmp resync, the depth
bound, fiber shadow stacks, a second thread, the dump and the F12 path, and
prints the overhead.

## GPU back end

The pushbuffer executor (`nv2a_pb_exec.c`, `RECOMP_PB_EXEC`) decodes what a
title asks the NV2A to do and, by default, carries it out on the CPU into
guest memory. `nv2a_gpu_backend.h` lets a back end take that work over at
the level the GPU sees it, so the transform, rasterisation and shading can
run on a real GPU. (`nv2a_backend.h`, the older interface, still hands over
triangles the CPU has already transformed; a GPU-level back end takes
precedence when both are registered.)

Per draw batch the executor passes an `Nv2aGpuDraw`:

| Part | What |
|------|------|
| vertices | per attribute the NV097 type, size and stride, a host pointer to vertex `first` and the readable span (validated against guest memory), its guest address, and the current value for attributes without an array; `nv2a_gpu_attr_decode()` is the CPU path's own decoder |
| indices | vertex numbers in draw order, the SET_BEGIN_END primitive, `first` and `vertex_count` |
| transform | `PROGRAM` (program memory, start slot, the 192 constants, CXT_WRITE), `FIXED` (composite matrix, c[59], which attributes hold colour and stage-0 coordinates, lighting through the register mirror) or `SCREEN` (pre-transformed) -- decided by the same tests the CPU path applies |
| textures | stages 0-3: address, size, pitch, format, normalised or texel coordinates, levels, cube, the bytes the image occupies, wrap modes, filter, border, palette and the raw FORMAT/CONTROL registers |
| combiners | the raw `Nv2aCombiner` registers and whether the title has programmed them |
| state | `Nv2aRenderState` (blend, depth, stencil, cull, alpha test, colour mask) and the whole Kelvin register mirror for anything not decoded yet |

plus an `Nv2aGpuSurface` (colour address, pitch, format, clip, anti-aliasing
factor, swizzled size, zeta address and format), `clear()` with the CPU
path's rectangle, and `flip()` with the surface just finished. Registered,
the back end owns drawing, clears and presentation: the CPU rasteriser does
not touch colour or depth in guest memory and the window is not fed from
guest memory at the flip.

Threading and ownership: every call comes from the executor's thread (the
NV2A poll thread), one at a time; every pointer in a descriptor is borrowed
for that call only.

**The D3D11 back end** (`src/video/nv2a_d3d11.c`, Windows), phase A:

- vertex programs become HLSL through `nv2a_vsh_hlsl.c`, which restates the
  interpreter (`nv2a_vsh_interp.c`) instruction by instruction -- its field
  table, the R1 rule for paired ILU writes, a0 rounding, default outputs --
  and are compiled once per distinct program. (The D3D8 layer's
  `d3d8_vsh.c` decodes the words with a different field layout and is left
  to that layer.) Fixed-function transform and lighting run in a built-in
  shader with the CPU path's `lit_color()` formulas;
- every shader ends with the position in logical surface pixels times w,
  scaled by the anti-aliasing factor: an affine image of clip space, so the
  GPU clips (near plane included) and interpolates perspective-correctly;
- textures are decoded through the executor's own sampler (every format it
  can sample), cached by address and format and re-hashed once per frame;
- colour targets (B8G8R8A8) and depth targets (D24S8) stand for the guest
  surfaces; clears go through a quad so a clip rectangle, per-channel flags
  and depth or stencil alone all work; blend, depth, stencil and alpha test
  follow the title;
- pixels: stage 0 texel times diffuse, the CPU path's stand-in for the
  combiners;
- the flip reads the finished target back and hands the framebuffer window
  the frame (`xbox_FramebufferWindowPresentPixels`).

| Variable | Effect |
|----------|--------|
| `RECOMP_NV2A_BACKEND=d3d11` | use the D3D11 back end (read by `nv2a_d3d11_install_from_env()`, which `templates/new-game/src/main.c` calls after `xbox_kernel_bridge_init()`) |
| `RECOMP_NV2A_D3D11_WARP=1` | render on WARP, the software device |
| `RECOMP_NV2A_D3D11_CULL=1` | honour the title's cull state (off by default: the CPU path draws both faces) |

If the device cannot be created the back end unregisters itself and the
CPU path carries on. `tests/nv2a_gpu_d3d11` drives the same pushbuffer
scenes -- clears, a vertex-program triangle, fixed-function unlit and lit,
a swizzled textured quad, perspective texturing, depth ordering, blending --
through both paths on WARP and compares the images.

What comes next, and where it plugs in:

- **B, combiners**: generate the pixel shader from `Nv2aGpuDraw.combiner`
  (`src/d3d/d3d8_combiners.c` and `nv2a_combiner.c` as references), bind
  stages 1-3 (already described), fog and specular from the register mirror.
- **C, render targets**: sample a target that a stage's address names
  instead of guest memory, swizzled surfaces as textures, and write frames
  (and surfaces the CPU reads) back into guest memory.
- **D, performance**: native input formats instead of float4 conversion,
  vertex/index caching by guest address, dirty tracking for textures,
  format-native texture upload, a shared texture with the presenter in place
  of the readback, an anti-aliased resolve.

## Synchronization

Full implementations of:

| Xbox API | Win32 Implementation |
|----------|---------------------|
| NtCreateEvent | CreateEvent |
| NtSetEvent / KeSetEvent | SetEvent |
| NtWaitForSingleObject | WaitForSingleObject |
| NtWaitForMultipleObjectsEx | WaitForMultipleObjects |
| NtCreateSemaphore | CreateSemaphore |
| NtReleaseSemaphore | ReleaseSemaphore |
| RtlInitializeCriticalSection | InitializeCriticalSection |
| RtlEnterCriticalSection | EnterCriticalSection |
| RtlLeaveCriticalSection | LeaveCriticalSection |

## NTSTATUS Codes

```c
#define STATUS_SUCCESS                0x00000000
#define STATUS_TIMEOUT                0x00000102
#define STATUS_PENDING                0x00000103
#define STATUS_NO_MEMORY              0xC0000017
#define STATUS_ACCESS_DENIED          0xC0000022
#define STATUS_OBJECT_NAME_NOT_FOUND  0xC0000034
#define STATUS_OBJECT_NAME_COLLISION  0xC0000035
// ... full list in kernel.h

#define NT_SUCCESS(Status) ((NTSTATUS)(Status) >= 0)
```

## Calling Conventions

| Convention | Used By | Example |
|-----------|---------|---------|
| `__stdcall` | Most kernel functions | `xbox_NtCreateFile(...)` |
| `__fastcall` | Kf* and ObfDereference | `xbox_KfRaiseIrql(NewIrql)` |
| `__cdecl` | Variadic functions | `xbox_DbgPrint(format, ...)` |
