# Legacy x86 Target: 32-bit, no-SSE2, DX8-class GPU

An analysis of what it would take to add a build profile that produces
recompiled titles runnable on an Athlon XP + GeForce4 Ti 4200 class machine.

**Verdict up front:** the recompiler is already almost entirely ready. The
generated C code needs essentially no changes to run on a 32-bit CPU without
SSE2. The runtime is the problem, and within the runtime one item -- the
graphics backend -- is 90% of the work. The other blockers are each a day to a
week.

---

## 1. Target hardware, stated precisely

Getting this right matters, because one of the assumptions in the goal is off
in a way that changes the design.

| | Xbox (what we recompile *from*) | Athlon XP + GF4 Ti 4200 (target) |
|---|---|---|
| CPU | Pentium III "Coppermine" 733 MHz | K7 Barton/Thoroughbred, 1.4-2.2 GHz |
| SIMD | MMX, **SSE1**, no SSE2 | MMX, **SSE1**, 3DNow!, no SSE2 |
| FPU | x87 | x87 |
| Pointer width | 32-bit | 32-bit |
| GPU | NV2A | NV25 |
| Vertex shaders | NV2A VSH (vs.1.1 superset) | vs.1.1 in hardware |
| Pixel pipeline | 8 general + 1 final register combiner | 8 general + 1 final register combiner |
| Texture units | 4 | 4 |

Two things fall out of that table.

**The "no SSE2" requirement is free.** The Xbox CPU is a Pentium III. It has
no SSE2 either. No Xbox title's machine code can contain an SSE2 instruction,
so the recompiler is never asked to lower one. The only way SSE2 gets into the
output binary is if the *host compiler* decides to use it for ordinary float
and double math -- which MSVC x86 does by default (`/arch:SSE2` has been the
x86 default since VS2012). That is a one-flag fix, covered in section 4.

**The GPU claim needs correcting, and the correction is good news.** A GeForce4
Ti 4200 is not DX9 hardware. It is NV25 -- DirectX 8.1 class silicon with a DX9
*driver*. Its caps report vertex shader 1.1 and pixel shader 1.3; it has no
shader model 2.0, no floating-point render targets, no `Texture2D.Sample`.
Nothing in the current D3D11/SM5 pipeline can run on it.

But NV25 is the closest consumer part that ever shipped to the NV2A, and it is
much closer than any DX9 part. Same combiner count, same texture unit count,
same vertex shader generation, same vendor extensions. Structurally, an NV25
backend is a *better* match to the Xbox GPU than the current D3D11 backend --
the Xbox's register combiners map nearly 1:1 onto `NV_register_combiners2`,
which the Ti 4200 exposes. That reframes the graphics work from "emulate NV2A
on a weaker GPU" to "stop emulating and drive the hardware directly."

Host OS is assumed to be **32-bit Windows XP**. That assumption drives most of
the remaining constraints, so it is worth confirming before starting work.

---

## 2. What already works in your favour

Five structural properties of this codebase make the CPU side of the goal
nearly free. These are load-bearing findings; the effort estimates in
section 7 depend on them.

### 2.1 Generated code carries no pointer-width assumptions

Guest registers are `uint32_t` (`templates/runtime/recomp_types.h:155`), guest
pointers are `uint32_t`, and guest memory is reached through
`XBOX_PTR`/`MEM32` rather than by casting a guest value to a host pointer.
Grepping the whole recompiler for 64-bit assumptions turns up nothing but
carry-flag arithmetic:

```
tools/recomp/lifter.py:1488:  _cf = (int)((((uint64_t)(dst) + (uint64_t)(src)) >> 32) & 1);
```

`uint64_t` on a 32-bit compiler is a two-register value, not an error. This
compiles and is correct; it is merely a few instructions slower than a
32-bit-native carry test would be (see section 5.3 for an optional
improvement).

### 2.2 SSE is lifted to portable scalar C, not to intrinsics

There is not one `_mm_*` intrinsic anywhere in the project. `_lift_sse`
(`tools/recomp/lifter.py:2363`) emits plain C: `sqrtf()`, ternary min/max,
`a + b`. The XMM register file is a union of lane views
(`recomp_types.h:372`) with lane-wise loops:

```c
RECOMP_XMM_LANEWISE(XMM_ADD, a.f[i] + b.f[i])
```

The header says so explicitly: *"The helpers are lane-wise C rather than host
intrinsics."* Whatever the reason that decision was originally made, it means
the SSE-free requirement costs nothing at the codegen level.

### 2.3 x87 is lifted to `double`

`extern RECOMP_TLS double g_fp_stack[8]` (`recomp_types.h:160`). An Athlon XP
has a full x87 unit. No issue.

### 2.4 Atomics are 486-era instructions

`RECOMP_ATOMIC_ADD32` / `RECOMP_ATOMIC_CAS32` (`recomp_types.h:213`) compile to
`lock xadd` and `lock cmpxchg`. Both predate the K7 by a decade.

### 2.5 The runtime already has a two-backend build and a POSIX compat layer

Every subsystem's `CMakeLists.txt` is already shaped as
`if(WIN32) ... else() ... endif()` -- D3D11 vs OpenGL 3.3, XAudio2 vs SDL2.
`src/platform/win32_compat.c` already reimplements the Win32 primitives the
Vista+ APIs provide, for POSIX. Both are the seam a third profile plugs into,
and the compat layer already demonstrates the shape of every shim section 4
asks for.

`/LARGEADDRESSAWARE` is already in `templates/new-game/CMakeLists.txt:96`.

---

## 3. The one real blocker: graphics

Everything in the render path targets Direct3D 11 with shader model 5, or
OpenGL 3.3 core. Neither exists on NV25.

**What is D3D11/SM5 today:**

| File | Size | What it does |
|---|---|---|
| `src/d3d/d3d8_device.c` | 57 KB | `D3D11CreateDeviceAndSwapChain` (line 211), DXGI swap chain |
| `src/d3d/d3d8_shaders.c` | 51 KB | Fixed-function HLSL to `vs_5_0` / `ps_5_0` |
| `src/d3d/d3d8_combiners.c` | 39 KB | Register combiners to HLSL to `ps_5_0` |
| `src/d3d/d3d8_vsh.c` | 51 KB | NV2A vertex shader to HLSL to `vs_5_0` |
| `src/d3d/d3d8_resources.c` | 85 KB | Textures, surfaces, buffers on D3D11 |
| `src/nv2a/nv2a_pgraph_d3d11.c` | 27 KB | Push-buffer NV2A path, also D3D11 |

Three separate reasons this cannot be retargeted by tweaking flags:

1. **DXGI does not exist on Windows XP.** It requires WDDM. This is not a
   feature-level problem you can negotiate down -- `D3D11CreateDeviceAndSwapChain`
   is unavailable, so no `D3D_FEATURE_LEVEL_9_1` fallback helps.
2. **SM5 HLSL syntax.** `Texture2D tex0 : register(t0)`, `cbuffer`,
   `SV_TARGET`, `.Sample()` -- all SM4+. The Ti 4200 tops out at ps.1.3.
3. **ps.1.3 is strictly weaker than NV2A's combiners.** Eight general combiners
   plus a final combiner with its own multiplexer do not fit into ps.1.3's four
   texture ops and eight arithmetic ops. Targeting D3D9 with ps.1.3 would lose
   real rendering, not just performance.

### 3.1 Recommended approach: fork the OpenGL backend, not the D3D11 one

The strategic finding of this analysis: **`src/d3d/d3d8_gl.c` (44 KB) already
exists** as a complete D3D8-API-on-OpenGL implementation for the POSIX build.
It targets GL 3.3 core with GLSL, which NV25 cannot run -- but the D3D8 API
surface, the resource lifetime management, the state translation and the
swizzle handling are all already written against a GL-shaped backend. That is
the head start.

The legacy backend is a downgrade of that file to:

- **GL 1.4/1.5 core** instead of 3.3 core.
- **`NV_vertex_program`** (or `ARB_vertex_program`) instead of GLSL vertex
  shaders. NV2A VSH is a superset of vs.1.1: 136 instruction slots against
  128, 192 constants against 96, and MAC+ILU dual-issue. Most title shaders
  fit; a minority will need splitting or rejection.
- **`NV_register_combiners` + `NV_register_combiners2`** instead of GLSL
  fragment shaders. This is the part that makes the whole approach viable --
  it is the same hardware block the Xbox has, exposed through the same vendor
  extension family, so the existing combiner IR in `d3d8_combiners.c` can be
  emitted as extension calls instead of HLSL text.
- **`NV_texture_shader`** for the texture addressing modes the Xbox exposes
  beyond plain sampling.

`d3d8_vsh.c` and `d3d8_combiners.c` are the right files to reuse: both already
*parse* the Xbox formats into an intermediate form and then emit HLSL. The
parse half stays; only the emit half is rewritten. That is a meaningful
fraction of the 90 KB already banked.

`nv2a_pgraph_d3d11.c` (the push-buffer path used by titles that bypass D3D8)
needs the same treatment and has no GL counterpart to start from.

### 3.2 Honest scope

This is the dominant cost of the entire project: roughly **2-4 months** of
focused work to a backend that renders real titles, versus days-to-weeks for
every other item in this document combined. Any plan should sequence it last,
after the CPU-side profile is proven working against the existing backends.

---

## 4. Secondary blockers

Each of these is real but bounded.

### 4.1 Host compiler will emit SSE2 unless told not to

MSVC x86 defaults to `/arch:SSE2`. Nothing in the project overrides it -- the
only compile options set anywhere are `/W4 /O2` and warning suppressions.

- **MSVC:** `/arch:IA32`. Note the side effect: float and double math reverts
  to x87 with 80-bit intermediates, so results will differ in the low bits
  from the current builds. If the conformance harness (`tools/conformance/`)
  compares against reference traces, expect drift.
- **GCC/Clang:** `-march=athlon-xp -msse -mno-sse2 -mfpmath=sse`. Athlon XP
  has SSE1, so scalar floats can stay in XMM registers -- faster than x87 and
  avoids the 80-bit intermediate divergence. Doubles still go to x87.

### 4.2 Vista+ Win32 APIs used unconditionally

Found by grep; all are XP blockers at load time (missing imports in
`kernel32.dll`), not runtime failures:

| API | Sites |
|---|---|
| `InitializeConditionVariable`, `SleepConditionVariableCS`, `WakeConditionVariable`, `WakeAllConditionVariable` | `src/nv2a/qemu_shim.h:130-142`, `src/apu/apu_shim.h:67` |
| `InitOnceExecuteOnce` | `src/kernel/kernel_rtl.c:261` |
| `GetTickCount64` | `src/kernel/kernel_bridge.c:1949,2210,2256`, `src/kernel/kernel_hal.c:733` |

All three already have working non-Vista implementations in
`src/platform/win32_compat.c` (lines 139-168, 995-1002) -- written for POSIX,
but the *shape* transfers directly. A condition variable on XP is an event
plus a waiter count; `GetTickCount64` is `GetTickCount` plus a wrap counter.

Effort: about a day. The main change is making `win32_compat.c` compile on
`_WIN32` too -- it is currently wrapped in `#if !defined(_WIN32)` (line 11)
and `src/platform/CMakeLists.txt:24` makes `platform` an INTERFACE library
with no sources on Windows.

### 4.3 Audio output is XAudio2

`src/apu/apu_xaudio2.c:53` calls `XAudio2Create`, with
`#pragma comment(lib, "xaudio2.lib")` on line 22. A modern Windows SDK links
XAudio2 2.8+, which is Windows 8 inbox and unavailable on XP. XAudio2 2.7 from
the June 2010 DirectX redistributable does run on XP, so one option is pinning
to that SDK; the cleaner option for a legacy profile is a `waveOut` or
DirectSound8 backend, since the APU already does all mixing itself in software
(`apu_vp.c`, `apu_dsp.c`) and only needs a sink for finished stereo frames.

Note `src/audio/dsound_device.c` is not an alternative -- its own comments mark
the XAudio2 output as "(future)" and it currently has no output backend at all.

Effort: 2-3 days for a `waveOut` sink.

### 4.4 FMV playback is Media Foundation

`src/video/video_player.c:20-21` includes `<mfapi.h>`/`<mfidl.h>` and
`src/video/CMakeLists.txt:11` links `mfplat mfreadwrite mfuuid mf`. Media
Foundation is Vista+ with no XP path.

Two options: drop `xbox_video` from the legacy profile (titles lose FMV but
generally still boot and play), or write a DirectShow player. The first is a
day; the second is 1-2 weeks and needs codec availability on the target
machine sorted out separately.

### 4.5 Toolchain

VS2022 has no XP-targeting toolset. Options, best first:

1. **MinGW-w64 i686** with `-D_WIN32_WINNT=0x0501`. No CRT redistribution
   problem, and the GCC flags in section 4.1 are the better ones anyway.
2. **VS2017 with the `v141_xp` toolset** -- the last MSVC that targets XP.
3. Clang with an old CRT -- workable but the least trodden path.

`/bigobj` (already in the template at line 98) is needed either way; generated
translation units are large.

---

## 5. The memory model needs restructuring for 32-bit

This is the subtlest finding and the one most likely to be missed until it
fails at runtime.

**Background reading:** `docs/technical/memory-layout.md` is the repo's own
explanation of the current model and is worth reading first -- particularly
*Why CreateFileMapping, Not VirtualAlloc* (line 45, the 26-bit bus and the
mirror loop), *Address Translation: The XBOX_PTR Macro* (line 95), *The Memory
Offset* (line 125), and the layout diagram at line 279. The header comments in
`src/kernel/xbox_memory_layout.h:405-420` and `xbox_memory_layout.c:1670-1700`
are more current in places (the doc says 33 mirrors at line 199; the header
says `XBOX_NUM_MIRRORS 28`).

Guest memory access is a **flat offset**:

```c
/* templates/runtime/recomp_types.h:334 */
#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)
```

Host VA = guest VA + one constant. The runtime then reserves each guest
aperture at `guest_base + g_memory_offset`:

```c
/* src/kernel/xbox_memory_layout.c:1450 */
uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
g_contig_memory = VirtualAlloc((LPVOID)contig_native, XBOX_CONTIG_SIZE, ...);
```

The guest apertures that must be mapped are:

| Guest range | Size | Purpose |
|---|---|---|
| `0x00000000` | 64 MB (128 MB devkit) | RAM, XBE image, stacks, heap |
| `0x04000000`-`0x74000000` | **28 x 64 MB = 1792 MB** | RAM wrap mirrors (`XBOX_NUM_MIRRORS`, layout header line 413) |
| `0x80000000` | 64 MB | `MmAllocateContiguousMemory` window (`kernel.h:380`) |
| `0xF0000000` | 64 MB | Tiled / write-combined aperture, aliases RAM (`layout header:419`) |
| `0xFD000000` | 16 MB | NV2A register aperture |
| `0xFE800000` | 8 MB | MCPX aperture |
| `0xFF000000` | 1 MB | Flash |

That is **~1.96 GB of reserved address space**, laid out across a **~4.08 GB
span** (the top of flash is guest `0xFF100000`).

**To be clear about what that 1.96 GB is:** it is address space, not memory.
Committed RAM is 64 MB. The 1792 MB of mirrors is *the same 64 MB mapped 29
times* -- 29 views of one file-mapping section, all aliasing the same physical
pages. The reason is the console's 26-bit address bus: 2^26 is exactly 64 MB,
the address lines above bit 25 are not wired, so physical RAM repeats every
64 MB and guest `0x04070000` is the same DRAM cell as `0x00070000`. Titles
depend on it -- `xbox_memory_layout.c:1672` records RenderWare's memory walker
crossing the boundary and reading mirrored data across 256+ MB, and title init
code writing structures past 64 MB that wrap into real RAM on hardware.

So the current design has the MMU perform `va % 64MB`. On a 64-bit host that
is free: user address space is 128 TB, and 1.86 GB of reservations is a
rounding error -- which is why it has never needed attention. On XP32's 2 GB
it is fatal.

A consequence worth stating separately: **the 128 MB devkit configuration
cannot work on 32-bit at all.** 29 x 128 MB is 3.7 GB of reservations, which
does not fit in a full 4 GB address space, never mind 2 GB. Retail 64 MB only,
and the flat layout cannot serve as the Win10 checkpoint in step 5 for a title
that needs devkit RAM.

Two independent failures follow, and they need different fixes:

**Span.** A flat offset means host VA = guest VA + one constant, so the host
must be able to *reach* `0xFF100000 + offset`. XP32 gives 2 GB of user address
space (3 GB with the `/3GB` boot switch). No offset value helps -- a negative
offset would push low RAM below zero. Roughly the top half of the required
span is simply unaddressable. The `VirtualAlloc` calls fail, and the current
code only warns:

```
WARNING: contiguous window at 0x%08X failed (error %lu);
pinned physical allocations will fault
```

**Volume.** Even ignoring span, the base view plus 28 mirrors alone want
1.86 GB of reserved address space. After `ntdll`, `kernel32`, `user32`,
`gdi32`, `opengl32`, the CRT, the display driver, thread stacks and the host
heap, XP32 has perhaps 1.6-1.8 GB left and it is fragmented. It does not fit,
and `/3GB` buys volume without buying span.

The mirrors are not optional decoration: they emulate the Xbox address decoder
wrapping physical RAM every 64 MB, and the code comments record real titles
depending on both them and the tiled alias.

Note in passing: a 32-bit LAA process on a *64-bit* host gets close to 4 GB and
could survive an identity map. That matters for sequencing (see step 5 in
section 5.3) but not for the final target.

### 5.1 Why this is the hardest part of the project

Graphics (section 3) is more *work*. The memory model is *harder*, and riskier,
for four reasons.

**It is a load-bearing invariant, not a module.** `host = guest + constant` is
assumed in roughly 200 places, in both directions:

| Form | Where |
|---|---|
| `XBOX_PTR` / `MEM8/16/32` | every guest memory access in generated code |
| `XBOX_TO_NATIVE(va)` | **157 invocations** across 148 lines of `kernel_bridge.c` (a `grep -c` says 156, counting the `#define` and comments) |
| `BRIDGE_MEM8/16/32` | `kernel_bridge.c:60,81,82`, plus four `VirtualProtect` calls |
| `xbox_GetMemoryOffset()` as a base | **~35 sites** in the device models and diagnostics: `nv2a_pb_exec.c` (11), `ohci.c` (5), `fb_present.c:176`, `kernel_thunks.c:435`, `recomp_trace.c:157,164`, `kernel_rtl.c:343,378`, `nv2a_pb_replay.c:75`, `nv2a_pb_test.c:18`, several in `xbox_memory_layout.c` |
| `guest = host - offset` | `kernel_rtl.c:410,489,494,519`; the VEH handler; `recomp_trace.c`; `xbox_IsXboxAddress` (`xbox_memory_layout.c:1902`); `nv2a_hook_handle_vram` (`nv2a_mmio_hook.c:401`) |
| offset-as-base-pointer, then `mem[va]` | `kernel_bridge.c:1128`, `recomp_trace.c:248` |
| bulk pointers in **generated** code | `rep movs`/`rep stos` lift to `memcpy`/`memset` over raw `XBOX_PTR(edi/esi)` for length `ecx` (`lifter.py:2075-2104`), including `_d + _n <= _s` overlap comparisons that assume one flat region |

A graphics backend sits behind an interface: it can be stubbed, tested in
pieces, and be wrong without corrupting anything. The memory model cannot be
wrong at all -- a mistranslated address is silent corruption that surfaces
thousands of guest instructions later, in a different subsystem.

**It is bidirectional, and the fix breaks the reverse direction.** Computing
the mirrors instead of mapping them makes host-to-guest translation *ambiguous*:
one host address becomes many legal guest VAs. Every `guest = host - offset`
site becomes unanswerable in general. The consolation is that host regions are
disjoint, so the ambiguity exists only within RAM, and no consumer appears to
need the alias rather than the canonical VA -- see the reverse-direction
discussion in section 5.3. But the sites have to be found and converted
deliberately, and two of them are already wrong in the same way today.

**Bulk operations can cross the wrap.** `XBOX_TO_NATIVE(va)` returns *one*
pointer and the callee walks it for an arbitrary length -- `memset`,
`VirtualProtect`, `RtlUnicodeStringToAnsiString`, RC4 over a guest buffer -- and
the generated `rep movs` does the same. Once the mirrors are computed rather
than mapped, a range running off the top of the mapped region walks into the
next host allocation instead of continuing at physical page 0. This is the
problem the overflow view in section 5.3 exists to solve, and it is the reason
a pure mask is not sufficient on its own.

**The performance cost cannot be measured until late** -- and cannot be
measured at all until the conformance harness is adapted, since
`tools/conformance/corpus_run.py:176-188` assumes guest VA equals host VA.
Whether the remaining per-access cost is affordable depends on the frame
budget, which is not known until the graphics backend exists.

### 5.2 The project has never been built 32-bit

Worth knowing before estimating: there is no working 32-bit baseline to start
from. `templates/new-game/src/main.c` reads `ep->ContextRecord->Rip` (lines
177, 186) and `->Rsp` (line 202) -- x86-64 `CONTEXT` fields that do not exist
in the 32-bit `CONTEXT`, where they are `Eip` and `Esp`. The template does not
compile for x86 today, and line 168 carries a `TODO: Implement mini x86-64
decoder`.

The same handler also compares a *host* fault address against a *guest*
constant:

```c
if (fault_addr >= 0xFD000000 && fault_addr < 0xFE000000)
```

which is only correct while the offset happens to be near zero. That is the
invariant leaking into a fourth place, and it has to become a reverse lookup.

### 5.3 The fix, and the order to do it in

**Stop asking the MMU to do the wrap; compute it.** The 28 mirrors exist for
one purpose: to make the MMU evaluate `va % period` during address
translation. That modulo is a single mask, and it is what the console itself
does, since the address lines above the bus width are not wired.

**But the period is not 64 MB, and getting this wrong reintroduces a fixed
bug.** The mirrors are placed at multiples of `g_memory_size`, not of RAM
(`xbox_memory_layout.c:1003`):

```c
/* Mirrors are placed at multiples of this, so growing it is what stops a
 * title's above-RAM allocations from aliasing low memory. */
g_memory_size = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;
```

RAM and the mapped range are deliberately different quantities
(`xbox_memory_layout.h:56-79`). `xbox_ReserveAlloc` (`:1884`) hands out
**distinct, separately backed pages above RAM** -- *"reservations come from the
mapped space above RAM instead. Those pages are already backed and distinct."*
So guest addresses in `[total_ram, map_size)` are real storage, **not** aliases
of low memory.

Masking with a hardcoded `0x03FFFFFF` would fold them onto low RAM and restore
exactly the failure the map-size mechanism exists to prevent: Half-Life 2's
allocator commits past the RAM boundary at `0x04F80000`, which at a 64 MB
period aliases the live heap at `0x00F80000`, and a `CUtlRBTree` element array
at `0x0CB80000` had its links overwritten between one insert and the next
search. `kernel_bridge.c:797` reports the aliasing with `%`, not `&`, precisely
because the period is a runtime value that need not be a power of two.

So:

```c
ram_base + (va & g_xbox_wrap_mask)     /* mask = g_memory_size - 1 */
```

with **`g_memory_size` forced to a power of two** -- `xbox_SetMapSize()`
currently accepts any byte count, so the legacy profile must round it up and
say so. Rounding up costs address space and commit, never correctness: it only
moves the wrap further out, and the range in between is backed by
`xbox_ReserveAlloc` anyway.

One `AND` on the hot path, and 1792 MB of reservations become zero. The result
is also *more* faithful than today: the current mirrors run out at guest
`0x74000000` and anything above faults, whereas hardware wraps without limit.
(`memory-layout.md:197` already records ~4 mirror views failing to map on
Windows 11, handled as an acceptable loss.)

A corollary worth stating, since an earlier draft of this document got it
backwards: **the 128 MB devkit configuration is fine under the computed
model.** It is only impossible under the flat model, where 29 real views of
128 MB need 3.7 GB.

**The mask alone is not enough, and this is the part worth being careful
about.** It fixes the *volume* problem only. The other apertures are not
aliases of RAM -- they are different storage with different contents:

| Guest | What it is |
|---|---|
| `0x80000000` | Contiguous pool -- **separate** 64 MB, deliberately not aliased (`xbox_memory_layout.c:1441`) |
| `0xFD000000` | NV2A registers |
| `0xFE800000` | MCPX registers |
| `0xFF000000` | Flash |
| `0xF0000000` | Tiled aperture -- this one *is* a RAM alias, so the mask covers it |

Masking `0x80000000` would produce `0x00000000` and drop the title's pinned
pools onto its own code, which is exactly what the existing comment says was
avoided: *"aliasing would put a title's pinned pools on top of its own code."*
So a range distinction is still needed -- not for the wrap, which needs no
test, but to separate "this is RAM, fold it" from "this is another device,
relocate it".

The cutoff at `0x80000000` is the sign bit, so the mask and the range test can
share one instruction -- mask with `0x80000000 | WRAP_MASK`, which preserves
bit 31 and therefore sets SF exactly when the address is an aperture:

```c
static inline void *XBOX_PTR(uint32_t va)
{
    uint32_t m = va & (0x80000000u | XBOX_WRAP_MASK);
    if ((int32_t)m >= 0)                    /* the vast majority: RAM */
        return (char *)XBOX_RAM_BASE + m;
    return xbox_aperture_ptr(va);           /* cold, out-of-line */
}
```

```
and  eax, 0x87FFFFFF     ; masks and sets SF in one op
js   .aperture
add  eax, XBOX_RAM_BASE  ; link-time constant, not a load
```

Two instructions plus a well-predicted branch. `XBOX_RAM_BASE` should be a
**link-time constant**, not a global: XP32 has no ASLR, so the bases can be
fixed at build time. That removes the load and the register entirely, and it
sidesteps any question about the compiler's alias analysis around a global
base pointer. Identity mapping (base 0) is still not achievable -- loader
allocations sit at `0x00010000` and the synthetic TIB at `0x00001000` -- so a
fixed non-zero base it is, and the target machine's DLL base collisions need
surveying before choosing it.

**Why this is preferable to a base table.** An earlier draft of this document
recommended a 256-entry, 24-bit-granular table as the hot path:
`g_xbox_seg_base[va >> 24] + (va & 0xFFFFFF)`. It works and is branch-free, but
it is worse on a K7: `g_xbox_seg_base[va >> 24]` depends on `va`, so it can
never be hoisted out of a loop -- one load per access, competing for the K7's
two load/store units. With a link-time constant base the branch version does
no load at all, and a branch taken >99% of the time is essentially free to
predict.

A table is still the right *implementation of the cold path*, at 16 MB
granularity (`>>28` cannot separate `0xFD000000` from `0xFF000000`). Two rules
matter there:

- **Every entry must cover a whole host-contiguous chunk.** MCPX at
  `0xFE800000` shares a 16 MB chunk with the synthetic thunk VAs at
  `0xFE000000`, so sub-chunk gaps must be reserved `PAGE_NOACCESS` -- otherwise
  a `>>24` lookup silently corrupts across the gap.
- **A guard chunk is mandatory on 32-bit**, not merely nice for debugging. A
  NULL or zero entry would send a wild high pointer into the executable's own
  image, which on a 2 GB layout is a live address.

**Bulk operations get an overflow view.** This is the answer to the
`XBOX_TO_NATIVE` problem in section 5.1: map a **second view of the first
64 MB at `ram_host + map_size`**. Any RAM copy of up to 64 MB then remains
correct through a single host pointer, because a range running off the top of
the mapped region continues into the overflow view exactly as it continues into
physical page 0 on hardware. That covers the generated `rep movs`/`rep stos`
with no lifter change at all, and it makes block-local pointer caching
(section 5.4) provably sound for displacements in `[0, 64 MB)`.

It does not cover everything, so it pairs with a mandatory bounded accessor --
`xbox_guest_ptr_n(va, n)` and `xbox_guest_strnlen()` -- for the kernel bridge.
The contiguous window gets a guard chunk after it rather than an overflow view,
since it is not an alias of anything.

Note this means `CreateFileMapping` stays. An earlier draft claimed it could be
replaced by a plain `VirtualAlloc` once the mirrors were computed; the overflow
view is a genuine second view of the same pages, so the section is still
required.

**The resulting budget:**

| | Today | After |
|---|---|---|
| RAM | 64 MB | 64 MB |
| 28 wrap mirrors | 1792 MB | 0 (one `AND`) |
| Tiled aperture | 64 MB | 0 (same `AND`) |
| Overflow view | -- | 64 MB reserved, 0 committed |
| Contiguous window | 64 MB | 64 MB (not aliased) |
| NV2A + MCPX + flash | 25 MB | 25 MB |
| **Total** | **~1.96 GB** | **~256 MB reserved, ~153 MB committed** |

That fits XP32 comfortably and `/3GB` is not needed -- worth avoiding anyway,
since it halves kernel VA and can destabilise period display drivers.

One caveat on those figures: they are the default case. A title that raises the
map size via `xbox_SetMapSize()` -- Half-Life 2 asks for reservations of 128 MB
and then 200 MB -- needs proportionally more, and that is committed
pagefile-backed memory, not just address space. Rounding the map size up to a
power of two adds to it again. The compact model still fits such titles on
XP32 where the flat model cannot fit any of them, but the headroom is not
unlimited and is worth computing per title.

**Migration order.** The sequencing matters more than the design here, because
each step is verifiable on the machine you already have:

0. **Adapt the conformance harness first.** `tools/conformance/corpus_run.py:176-188`
   assumes guest VA equals host VA, so it cannot validate the new model at all
   until it is taught to translate. Doing this first is what makes every later
   step verifiable; doing it last means the whole migration is unmeasured.
1. **Funnel every access through an accessor, on the current x64 build.** This
   is a larger population than the bridge alone:
   - 157 `XBOX_TO_NATIVE` invocations in `kernel_bridge.c` (across 148 lines --
     a `grep -c` reports 156 because it counts the `#define` and comments);
   - `BRIDGE_MEM8/16/32` (`kernel_bridge.c:60,81,82`) and four `VirtualProtect`
     calls in the same file;
   - the two offset-as-base-pointer idioms (`kernel_bridge.c:1128`,
     `recomp_trace.c:248`), replaced with `MEM8()`;
   - **~35 further sites in the device models and diagnostics** that use
     `xbox_GetMemoryOffset()` as a base: `nv2a_pb_exec.c` (11),
     `ohci.c` (5), `fb_present.c:176`, `kernel_thunks.c:435`,
     `recomp_trace.c:157,164`, `kernel_rtl.c:343,378`, `nv2a_pb_replay.c:75`,
     `nv2a_pb_test.c:18`, and several in `xbox_memory_layout.c` itself.

   Classify the bridge sites into fixed-size structs (roughly 60%; note the
   `Obf*` functions read a header at a **negative** offset, so a naive
   forward-range check is wrong for them), length-bounded buffers (~30%), and
   unbounded strings (~10%). The first two get a containment check, the third
   needs `xbox_guest_strnlen`.
2. **Force the map size to a power of two** and introduce
   `XBOX_WRAP_MASK`/`XBOX_RAM_BASE`, with the overflow view mapped.
3. **Find the stragglers by making every mirror `PAGE_NOACCESS`, then run.**
   An earlier draft proposed asserting that the masked and flat models agree on
   every access; that check is vacuous -- the *bytes* agree by aliasing while
   the *pointers* disagree by construction, so it proves nothing. Revoking
   access to the mirrors instead turns every site the funnel missed into a
   fault that names itself.
4. **Delete the mirror views.** The existing tiled-alias self-test
   (`xbox_memory_layout.c:1760`) writes through `0xF0001000` and reads back
   through `0x00001000`, so it validates the computed alias exactly as it
   validated the mapped one -- unchanged.
5. **Fix the reverse direction** (see below).
6. **Split the memory macros into load/store in the lifter** and measure on
   x64, before moving platform.
7. **Build 32-bit on Win10 -- in the *compact* layout, not the flat one.** An
   earlier draft suggested running 32-bit flat under Wow64 first, since a
   32-bit LAA process there has nearly 4 GB of user VA. That works only for
   default-configuration titles: a devkit or Half-Life 2 map size cannot fit
   the flat layout even in 4 GB. Use 32-bit compact as the checkpoint instead,
   which still separates the two variables that matter (32-bit correctness --
   including `Eip`/`Esp` under `#ifdef _M_IX86` -- from the XP platform).
8. **Then XP32.**

**The reverse direction.** Host regions are disjoint, so ambiguity exists only
*within* RAM, and no consumer actually needs the alias: the CRT lock lookup
wants the canonical VA anyway, and `xbox_cs_shadow` -- currently keyed on the
host pointer -- is *fixed* rather than harmed by canonicalisation. MMIO fault
handlers are unambiguous. So a linear scan over an `XboxRegion[]` of at most 8
entries suffices. Prefer passing guest VAs through the bridge so that reverse
lookup serves only fault handlers. Two further sites carry the same host-vs-guest
confusion as the VEH handler and need the same fix: `xbox_IsXboxAddress`
(`xbox_memory_layout.c:1902`) and `nv2a_hook_handle_vram`
(`nv2a_mmio_hook.c:401`), the latter being a third and contradictory model of
the tiled window.

**Performance, once it works.**

- **`volatile` cannot simply be dropped**, for two reasons. First, host threads
  write guest RAM that the guest spin-waits on -- the fence, frame and counter
  mirrors (`xbox_memory_layout.c:361-458,649`) with real host threads
  (`kernel_thread.c:108`); removing `volatile` naively hangs those titles.
  Second, an lvalue macro cannot be `volatile` on only one branch of a range
  test. Both are solved by the same change: **split the macros into
  `MEM32_LD`/`MEM32_ST` in the lifter**, with a compiler barrier at every
  back-edge and call. `_fmt_operand_write` (`lifter.py:203`) funnels into
  `_fmt_mem_write` (`:164`), so the change is contained -- roughly 21 direct
  emission sites plus 3 in `recomp_types.h`. This remains the single largest
  performance item in the generated code.
- **The same split makes the 32-bit MMIO decoder port unnecessary.** MMIO is
  currently fault-trapped through an **x86-64-only** VEH instruction decoder
  (`src/platform/mmio_decode.h:38-50`, with traps installed at
  `xbox_memory_layout.c:1583` and `ohci.c:752`) -- another thing that does not
  compile for 32-bit. With an explicit store path, the cold branch can dispatch
  MMIO writes directly instead of faulting and decoding. Choose one or the
  other, not both.
- **Resolve what can be resolved at translation time** -- see section 5.4.
- **32-bit-native carry.** Replace the `uint64_t` idiom in `lifter.py:1488`
  with `_cf = (result < operand)` under the legacy profile. Minor, but it is
  in the hottest code there is.

**Effort: 3-4 weeks**, dominated by step 1 (now ~200 sites rather than 157) and
the load/store split. An earlier draft of this document estimated 3-5 days,
before the mirror views and the site population were known.

### 5.4 How much of this can be decided at translation time

Since the code is being rewritten anyway, the obvious question is why any of
this needs to happen at runtime. The answer is a three-tier split, and the
first tier costs nothing at all to implement.

`_fmt_mem` (`lifter.py:115`) builds the address *arithmetic* as a C expression
and `_fmt_mem_read` wraps it in an accessor, so the generated code takes these
shapes:

| Emitted | Statically known? |
|---|---|
| `MEM32(0xFE800016)` | yes -- literal |
| `MEM32(XBOX_FS_BASE + 0x04)` | yes -- literal |
| `MEM32(ebp - 0x1C)` | yes -- always stack, therefore always RAM |
| `MEM32(esi)` | **no** |
| `MEM32(esi + eax * 4 + 0x10)` | **no** |

**Tier 1 -- literals resolve themselves, for free.** With `XBOX_PTR` written as
a `static inline` (or macro) over the guest address, `MEM32(0xFE800016)` gives
the C compiler a constant condition. It eliminates the `va < 0x80000000` branch
as dead, folds `xbox_aperture_ptr(0xFE800016)`, and emits
`*(uint32_t *)(g_mcpx_base + 0x16)` -- one load, no test, no mask. This needs
**no lifter work whatsoever**; it falls out of ordinary constant folding. It
covers absolute-addressed globals (MSVC emits absolute addressing for globals
in a 32-bit non-PIC binary, so there are many) and hardcoded MMIO pokes.

**Tier 2 -- stack accesses are statically provable, but only through `esp`.**
The lifter knows `op.mem_base`. When it is `esp` the target is always the guest
stack, always inside RAM, so it can emit `XBOX_PTR_RAM()`: a plain
`ram_base + va` with neither branch nor mask. A cheap lifter change, and stack
traffic is a large fraction of all accesses.

`ebp` must **not** be included without proof. FPO code uses `ebp` as a general
scratch register -- that is the documented reason it is the one register the
lifter makes a C local (`docs/pipeline/04-lifting.md:47`; over 20,000 Burnout 3
functions omit the frame pointer). An `ebp`-relative access is only provably a
stack access in a function whose prologue establishes a frame, so gate it on
that detection rather than on the register name.

**Tier 3 -- register-indirect through pointers cannot be resolved, ever.** Not
merely "not yet": for `MEM32(esi)` the lifter has no idea what `esi` holds. It
may point into RAM, into a `MmAllocateContiguousMemory` buffer at
`0x80100000`, or at a framebuffer in the tiled aperture. Two reasons no static
answer exists even in principle:

- **The same instruction sees different apertures in the same run.** A guest
  `memcpy` is one loop -- `MEM8(edi) = MEM8(esi)` -- and a title calls it with
  `esi` in RAM and `edi` in a pinned contiguous buffer at `0x80xxxxxx`, which
  is the standard pattern for staging vertex data. One pair of instructions,
  two apertures, concurrently. There is no correct static assignment.
- **Aperture bits are computed at runtime.** `0x80000000` is frequently
  produced by OR-ing bit 31 rather than written into the instruction --
  `xbox_memory_layout.c:581` documents `GET | 0x80000000` as the intended
  round trip in the pushbuffer path.

Tier 3 is the bulk of hot-loop work in a 3D title (structs, arrays, `this`
pointers), so the runtime path stays. But after tiers 1 and 2 are carved out,
what remains pays a predicted `js`, an `and` with an immediate, and an `add` of
a hoisted register -- roughly two instructions, not a dispatch.

#### The tempting version of tier 3, and why it does not work

The obvious idea is to normalise the pointer once where it is *defined* rather
than at every use: some earlier instruction loaded `esi` with a base address,
so translate it there and let the dereference be plain host arithmetic. It is a
real technique, and it is worth writing down why it cannot be applied to the
guest register itself.

**A guest register holds a guest value that the title observes.** `esi` is a
`uint32_t` global carrying a guest VA, and titles do far more with it than
dereference it:

```asm
cmp  esi, 0x80000000      ; is this pointer in the contiguous window?
sub  eax, esi             ; pointer difference
mov  [ebx+8], esi         ; store the pointer into a guest struct
or   esi, 0x80000000      ; the pushbuffer idiom (layout.c:581)
```

Put a host address in `esi` and all four are wrong. The third is the dangerous
one: it writes a host address into *guest memory*, where some other code path
will later load it, checksum the struct, or persist it.

**There is no single definition point, and no way to prove one.** `esi` takes
its value from a load, a `mov`, an `add`, a `lea`, a `pop`, a return value, or
a kernel HLE call. Normalising at definition requires proving each value is a
pointer rather than an integer -- sound pointer analysis over stripped binary
code. Normalising an integer that merely looks like a pointer corrupts it
silently.

**The mask does not distribute.** `(esi + eax*4 + 0x10) & M` is not
`(esi & M) + eax*4 + 0x10`. Hardware applies the wrap to the *final* address,
so normalising the base separately is not an identity -- it differs when
indexing crosses the 64 MB boundary. In practice objects do not straddle the
wrap, but it is an assumption, not an equivalence, and it belongs behind a
profile flag rather than in the default path.

**The safe version caches into a local, not into the register:**

```c
uint8_t *p = XBOX_PTR(esi);      /* once */
... *(uint32_t *)(p + eax*4 + 0x10) ...
```

`esi` keeps its guest value, so every comparison, subtraction and store stays
correct, and the translation is cached in something that cannot escape.

**And this is the C compiler's job, not the lifter's.** CSE and
loop-invariant hoisting are exactly what an optimiser does well. Other static
recompilers lift to LLVM IR and let LLVM do it; this one emits C, so the C
compiler is the optimiser. Which makes the priority order clear: **removing
`volatile` from RAM accesses matters more than any translation scheme**, because
while it is there the compiler is forbidden from doing either -- ten accesses
through the same `esi` will redo the same arithmetic ten times no matter which
design is chosen.

#### No decompilation step exists, and none is needed for this

Worth stating because it invites a wrong assumption: the pipeline never
produces decompiled code. Step 4 is *lifting* (`docs/pipeline/04-lifting.md`),
a 1:1 transliteration -- registers as globals, `PUSH32` for the stack, `MEM32`
for memory, `CMP_EQ` for flags, `RECOMP_ICALL` for indirect calls. No types, no
locals (`ebp` is the sole exception, and only because FPO functions would
otherwise corrupt each other's frame pointers), no recovered control flow.

`docs/DECOMP.md` is a *separate* job and says so in its first line. It uses
`tools.split` to emit one `.s` per function for a human to rewrite by hand, and
explicitly does not involve the recompiler. The two paths never meet, so there
is no later stage at which richer information becomes available.

That has one hard consequence and one convenient one. Hard: the general "`esi`
is a pointer" fact never arrives, because there is no type recovery on this
path -- so the definition-site normalisation above stays out of reach
permanently, not just for now. Convenient: tier 2 and the block-local caching
need nothing more than `op.mem_base` (already available at `_fmt_mem:130`) and
a scan of the function's instruction list to ask whether the base register is
written in between. The lifter already does exactly that kind of scan --
`_find_used_xmm` (`translator.py:1048`) walks the instructions to find which
XMM/MMX registers a function touches. Both wins are implementable today,
without adding a pipeline stage.

---

## 6. Where the flag goes

There are two independent build stages, so two flags. The good news from
section 2 is that the first one barely has to do anything.

### 6.1 Recompiler: `--target-profile`

```
python -m tools.recomp default.xbe --target-profile legacy-x86
```

`tools/recomp/config.py` is the natural home -- it already holds the
per-invocation target description and has the `set_game_name()` /
`configure_from_xbe()` pattern to follow. The existing flag list
(`tools/recomp/__main__.py:156-220`) is where the argument is declared.

What the profile actually changes in codegen:

1. Stamps `#define RECOMP_TARGET_LEGACY_X86 1` into the generated header, so
   the runtime headers select the legacy macro set.
2. Selects the masked `XBOX_PTR` and the `MEM*_LD`/`MEM*_ST` split
   (a header change gated on that define, plus the emission-site change in
   `_fmt_mem_write`).
3. Optionally emits the 32-bit-native carry form (section 5.3).

That is close to the whole list. The generated C is already portable; the
profile is mostly a define plus a header selection. This is the cheapest part
of the project and should be done first, because it can be validated on a
modern machine before any legacy hardware is involved.

### 6.2 Runtime: `-DXBOXRECOMP_TARGET=legacy32`

The refactor this needs: every subsystem's `CMakeLists.txt` currently branches
on `if(WIN32)`. That two-way switch has to become a variable-driven selection,
because "Windows" no longer implies "D3D11 + XAudio2 + Media Foundation".

| Subsystem | Current `if(WIN32)` | `legacy32` |
|---|---|---|
| `src/platform` | INTERFACE, no sources | Static lib; compile `win32_compat.c` with XP shims (4.2) |
| `src/d3d` | `d3d8_device.c` + 5 more, links `d3d11 dxgi` | `d3d8_gl_legacy.c`, links `opengl32` |
| `src/nv2a` | `nv2a_pgraph_d3d11.c` | `nv2a_pgraph_gl14.c` |
| `src/apu` | `apu_xaudio2.c` | `apu_waveout.c`, links `winmm` |
| `src/video` | links `mfplat mfreadwrite mf` | excluded, or DirectShow |
| all | `/W4 /O2` | plus `/arch:IA32`, `_WIN32_WINNT=0x0501` |
| game exe | `/LARGEADDRESSAWARE /bigobj` | unchanged (already correct) |

The umbrella target in the root `CMakeLists.txt:62` also needs to drop
`xbox_video` conditionally.

Add the profile as a cached CMake option validated against a known set
(`modern64`, `posix`, `legacy32`) so a typo fails at configure time rather
than producing a silently modern build.

---

## 7. Sequenced plan

Ordered so that each phase is verifiable and the expensive phase comes last.

| Phase | Work | Effort | Verifiable by |
|---|---|---|---|
| 1 | `--target-profile` flag + CMake profile plumbing; `/arch:IA32`; toolchain selection | 1-2 days | Builds clean; `dumpbin`/`objdump` shows no SSE2 opcodes |
| 2 | XP shims for condition variables, `InitOnce`, `GetTickCount64` | 1 day | Links against XP-era import libs; runs on modern Windows unchanged |
| 3 | **Computed memory model (5.3), including the first-ever 32-bit build** | **3-4 weeks** + tuning | Adapted conformance harness, `PAGE_NOACCESS` mirror straggler test, then the suite in a 32-bit compact build on Win10 |
| 4 | `waveOut` audio sink | 2-3 days | Audio plays in a 32-bit build |
| 5 | Drop `xbox_video` from the profile | 1 day | Titles boot; FMV skipped cleanly |
| 6 | **Legacy GL 1.4 + NV combiners graphics backend** | **2-4 months** | A title renders on real NV25 hardware |
| 7 | Performance work on real hardware | open-ended | Frame rate |

Phases 1-5 total roughly five to seven weeks and produce a 32-bit, SSE2-free
binary that still needs a modern GPU. That intermediate build is worth having
on its own: it proves the CPU side of the profile in isolation, on hardware
you already have, before committing to phase 6. Phase 3 dominates and should
not be reordered after phase 6 -- it changes the generated-code contract, so
doing graphics first means revalidating all of it afterwards.

---

## 8. Performance: the part to be honest about

Getting it to *build* and getting it to be *playable* are different problems,
and the gap is large.

The Xbox is a 733 MHz Pentium III with a GPU doing all fixed-function
transform, lighting and pixel work. An Athlon XP 2500+ (1.83 GHz) has more
clock and better integer IPC -- but the recompiled code pays a heavy constant
factor per guest instruction:

- Every guest register access is a thread-local global (`RECOMP_TLS`,
  `recomp_types.h:148`), i.e. an indirection through the TEB rather than a
  register. `#define eax g_eax` (line 870) means the C compiler cannot keep
  guest registers in host registers across statements.
- Every guest memory access is `volatile`, defeating caching, reordering and
  common-subexpression elimination (section 5.3).
- Flags are materialized into `_cf`/`_zf` variables on paths where the
  original hardware computed them for free.
- Indirect calls go through a binary-search dispatch table.
- x87 goes through a software stack array plus `g_fp_top`.

On a K7 with 256 KB of L2, that combination is expensive. A realistic
expectation: menu-heavy and light-3D titles plausibly reach real time; a
demanding title (Halo, Burnout 3) very likely does not, regardless of how
good the graphics backend is. The design in section 5.3 -- range-tested
addressing that enables dropping `volatile` on RAM -- is the highest-leverage
performance item available, and it is worth doing for its own sake even on
modern targets.

Worth deciding before phase 6: whether the goal is "a title runs on period
hardware" (achievable) or "a title runs *well* on period hardware" (much less
certain, and the answer is per-title).

---

## 9. Summary

- **CPU side: nearly free.** The Xbox itself has no SSE2, generated code is
  pointer-width-agnostic, SSE lifts to scalar C, x87 lifts to `double`. The
  work is one compiler flag plus a handful of Vista+ API shims.
- **Memory model: the hardest and riskiest item, and it goes first.** The flat
  offset needs ~1.96 GB of reservations across a ~4.08 GB span; XP32 offers
  2 GB. Computing the wrap instead of mapping it -- one `AND` against
  `g_memory_size - 1`, which is what the console's own address bus does --
  collapses 29 aliasing views into arithmetic (~1.96 GB down to ~256 MB
  reserved / ~153 MB committed), and improves fault diagnostics as a side
  effect. The mask period is `g_memory_size`, not a hardcoded 64 MB -- getting
  that wrong reintroduces a fixed Half-Life 2 corruption bug. A pure mask is
  not sufficient: bulk operations need an overflow view, and the aperture path
  needs a range test. The difficulty is not the design but the ~200 sites that
  assume the flat invariant in both directions, plus a conformance harness that
  currently assumes guest VA equals host VA. 3-4 weeks, and mostly verifiable
  on Win10 before any XP hardware is involved.
- **Graphics: the whole project.** D3D11/SM5 and GL 3.3 core are both
  unavailable on NV25. But NV25 is the closest silicon to NV2A ever shipped,
  and `NV_register_combiners2` is the same hardware block the Xbox has -- so
  the backend should be a downgrade of the existing `d3d8_gl.c` to GL 1.4 plus
  NV extensions, not a port to DX9 with ps.1.3.
- **Flag design:** `--target-profile legacy-x86` in `tools/recomp/config.py`
  for codegen (mostly a stamped define), and `-DXBOXRECOMP_TARGET=legacy32`
  converting every subsystem's `if(WIN32)` two-way branch into a three-way
  selection.
- Phases 1-5 (~5-7 weeks) give a verifiable 32-bit SSE2-free build that still
  needs a modern GPU. Phase 6 is 2-4 months. Do them in that order.

---

## 10. Appendix: what the build produces, and why the XBE stays

Orientation for anyone reading section 5 without the surrounding pipeline in
mind, since two questions come up every time.

### 10.1 The output is a native `.exe`, and nothing is interpreted

`templates/new-game/CMakeLists.txt:66`:

```cmake
add_executable(${PROJECT_NAME} WIN32
    ${GAME_SOURCES}
    ${RECOMP_GEN_SOURCES}      # GLOB "src/recomp/gen/*.c"
)
target_link_libraries(${PROJECT_NAME} PRIVATE xboxrecomp)
```

The pipeline is XBE to Python recompiler to C source to CMake/MSVC to one
native `.exe`, linking the eight runtime static libraries. "Static" describes
*when* the translation happens -- ahead of time rather than JIT -- not that the
binary is self-contained.

There is no CPU interpreter anywhere in the runtime; grepping for one finds
only unrelated uses of the word. `xbe_entry_point()` (`main.c:330`) is a call
into a compiled C function. **Every guest instruction that executes is native
x86 compiled from generated C.** This matters for section 5 only in that the
memory model is the one thing standing between that native code and the guest
address space it expects.

### 10.2 The XBE is still loaded at runtime -- as data, not code

```c
#define YOUR_GAME_XBE_PATH  "game\Your Game Title\default.xbe"   /* main.c:84  */
load_xbe(YOUR_GAME_XBE_PATH, &xbe_data, &xbe_size);                /* main.c:245 */
xbox_MemoryLayoutInit(xbe_data, xbe_size);                         /* main.c:255 */
```

What gets read out of it (`xbox_memory_layout.c:1123-1230`):

- the **image header** at `0x00010000` -- titles read the kernel thunk table,
  certificate data and section info from there;
- the **section table**, so any title's layout is handled rather than
  hardcoded;
- the **kernel thunk address** (file offset `0x0158`, XOR-encrypted, decoded
  with both retail and debug keys);
- the **bytes of every section**, copied to its original guest VA -- including
  `.text`, explicitly *"needed because memory walkers may scan code pages"*.
  So a title that checksums or reads its own code finds the right bytes at the
  right addresses, even though that code also runs as native C.

Reasons not to embed it, strongest first:

1. **Distribution.** The `.exe` carries code only; the user supplies their own
   copy of the title. This is the standard arrangement for this class of
   project.
2. **Flexibility.** A different region, a debug build or a patched revision can
   be swapped without re-running the recompiler.
3. **Build practicality.** A 636 KB `.text` and a 140 KB `.data` as C arrays on
   top of the already large `gen_*.c` files is unpleasant for the compiler.

Reason 3 is not a real constraint -- raw section bytes would be linked as a
binary blob (`objcopy`, `.incbin`, or an RC resource), not C arrays, and
`xbox_MemoryLayoutInit` already takes a pointer and a size rather than a path,
so `load_xbe()` is the only thing that would change. Embedding is therefore a
policy choice resting on reason 1, not an architectural limit.

Either way it is orthogonal to this document: the `.exe` is native x86 and the
XBE is never executed, so the choice affects neither `/arch:IA32`, nor the
memory model, nor the graphics backend.
