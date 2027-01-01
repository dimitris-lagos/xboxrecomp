# The Vulkan back end

A renderer for the pushbuffer executor, chosen with `RECOMP_NV2A_BACKEND=vk`.
It needs a 64-bit Windows host with a Vulkan 1.3 driver. Experimental: Direct3D
11 stays the default.

## Where it comes from

Everything here except `host/` is the renderer of
[recomplicated/xboxrecomp](https://github.com/recomplicated/xboxrecomp) (MIT) at
`452520951394`, with the changes below. Left out: its settings menu, performance panel and audio page (Dear ImGui). Its design is in
that project's documentation (nv2a-vulkan).

`host/` is ours: `nv2a_vk_host.c` turns the executor's
`src/kernel/nv2a_gpu_backend.h` calls into the interface the renderer was
written against, and provides the window, video overlay and guest memory
functions it asks for. `host/inc` and `host/video` hold the headers of that
interface.

Changed from that version, all in `nv2a_vk.c` and the files beside it:

- A w-buffered draw's polygon offset is added per pixel, in the buffer's own
  measure: car shadows vanished without it.
- Pipelines are saved to disk every 15 s while they are being made, not only at
  the end.
- The general pipelines are compiled behind the starting title, not before it
  (`nv2a_vk_pipelines_behind`).
- What guest memory was written comes from `src/kernel`'s dirty-page tracking
  (`host/guest_writes.c`).
- FSR 3.1, FSR 4 and DLSS (below).

## Building

    cmake -DXBOXRECOMP_VULKAN_INCLUDE=<folder of vulkan/vulkan_core.h>

A 64-bit build has it where those headers are found (the Vulkan SDK is found by
itself); `-DXBOXRECOMP_NV2A_VK=OFF` leaves it out.

Only the Khronos headers are needed, not the SDK. `vulkan-1.dll` is opened at run
time. The shaders are compiled in (`*_spirv.h`); `shaders/` is their source.

## Settings

The runtime's own variables are used where the renderer's are not set:

| Runtime | Renderer | |
|---|---|---|
| `RECOMP_RESOLUTION` | `RECOMP_NV2A_VK_SCALE` | nearest whole multiple of 480 lines, 1 to 5 |
| `RECOMP_NV2A_D3D11_SSAA=2` | `RECOMP_NV2A_VK_AA` | `ssaa4` |
| `RECOMP_NV2A_D3D11_ANISO` | `RECOMP_NV2A_VK_ANISO` | |
| `RECOMP_NV2A_D3D11_VSYNC=0` | `RECOMP_PRESENT_VSYNC` | `immediate`, else `fifo` |
| `RECOMP_WIDESCREEN=1` | `RECOMP_NV2A_VK_ASPECT` | `16:9`, else `4:3` |
| | `RECOMP_PRESENT_SMOOTHING` | `off`, `fxaa` or `smaa`: the settings window's "Edge smoothing" |

`RECOMP_NV2A_VK_STATS=1` logs what it drew and dropped.

## FSR and DLSS

Off by default, and only in a build that was given the SDKs. `RECOMP_NV2A_VK_UPSCALE=fsr`
(3.1), `fsr4` or `dlss` (the settings window's "Upscaling") draws the scene at a part of
`RECOMP_RESOLUTION` and makes it that large: `RECOMP_NV2A_VK_UPSCALE_PERCENT=67`, `59`, `50`
or `33` ("Upscaling quality"), to the nearest 30 lines and never below the title's own 480.
Without `RECOMP_RESOLUTION` it is made as large as the window shows it.

    -DXBOXRECOMP_FSR_SDK=<FidelityFX SDK 2.4.0>/Kits/FidelityFX
    -DXBOXRECOMP_DLSS_SDK=<DLSS SDK 310.9.16>

FSR needs `amd_fidelityfx_loader_vk.dll` and `amd_fidelityfx_upscaler_vk.dll`
beside the program (or in `RECOMP_NV2A_VK_FSR_DIR`), DLSS `nvngx_dlss.dll`
(`RECOMP_NV2A_VK_DLSS_DIR`). Nothing of either SDK is in this repository. Where
the card has no DLSS or no FSR 4, FSR 3.1 is used, and the log says why. AMD names
the Radeon RX 6000, 7000 and 9000 for FSR 4, on Vulkan with driver 26.10.1 or newer.
The first time FSR 4 is used its DLL compiles its shaders, about 10 s on an RX 6650 XT;
the picture stands still meanwhile.

- A title gives no motion. Each draw of the scene is looked for in the frame
  before (`nv2a_vk_motion.c`) and made once more with both frames' vertex
  constants, for motion, depth and a mask of what is new (`nv2a_vk_scene.c`).
- What the title draws over the finished scene, its instruments, is drawn again
  at the larger size and laid over the result (`nv2a_vk_upscale.c`).
- The scene's textures use the finer levels that belong to the larger size.
- A frame it cannot do this for (a cut, no scene, the picture read back) is
  stretched as without it. The log says why for the first eight, and counts them.
- The scene has one sample while an upscaler is on, whatever anti-aliasing is
  chosen; that comes back with the upscaler off.
- The menu over the running title has the same choice, and it takes effect at
  the next frame; only DLSS has to be on when the program starts. An upscaler
  that cannot start is off again, there too, and the log says why.

`RECOMP_NV2A_VK_UPSCALE=plain` goes the same way without an upscaler and
`RECOMP_NV2A_VK_SCENE_DUMP=<file name's start>` writes every picture on the way:
both are for looking for faults. `RECOMP_NV2A_VK_SCENE_DUMP_EVERY=<n>` keeps four
frames after one another in every n in memory and then writes them, with what FSR
gave and the title's overlay; the log says what each frame was. Writing stops the
title for a second or two: with `RECOMP_NV2A_VK_SCENE_DUMP_WHEN=<file>` the first
group waits until that file is there, so that presses in a menu are not lost. DLSS has been built, but its picture has not been
seen: no card for it was at hand.

## The first run

The driver compiles the pipelines when they are first drawn with. In the first
race of a program under a new path, or after its shaders changed, that takes
several processors for minutes and frames come late. They are kept in
`nv2a.cache` beside the program (`RECOMP_NV2A_VK_PIPELINE_CACHE`), saved while
the compiling goes on, so the next run has them.

## Limits

- Batches whose positions are already pixels and have no vertex program
  (`NV2A_GPU_XF_SCREEN`) are not drawn.
- Texture packs, the performance overlay and the frame dumps belong to the
  Direct3D 11 back end.

Test: `tests/nv2a_gpu_vk` draws the Direct3D 11 test's scenes and compares them
with the CPU path.
