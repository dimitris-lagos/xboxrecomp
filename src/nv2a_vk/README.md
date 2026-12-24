# The Vulkan back end

A renderer for the pushbuffer executor, chosen with `RECOMP_NV2A_BACKEND=vk`.
It needs a 64-bit Windows host with a Vulkan 1.3 driver. Experimental: Direct3D
11 stays the default.

## Where it comes from

Everything here except `host/` is the renderer of
[recomplicated/xboxrecomp](https://github.com/recomplicated/xboxrecomp) (MIT) at
`3edebb760357`, with the changes below. Left out: its settings menu, performance panel and audio page (Dear ImGui). Its design is in
that project's documentation (nv2a-vulkan).

`host/` is ours: `nv2a_vk_host.c` turns the executor's
`src/kernel/nv2a_gpu_backend.h` calls into the interface the renderer was
written against, and provides the window, video overlay and guest memory
functions it asks for. `host/inc` and `host/video` hold the headers of that
interface.

Changed from that version, all in `nv2a_vk.c` and the files beside it:

- Vertex programs are unrolled into shaders of their own (`nv2a_vk_unroll.c`).
- Vertices stay in card memory; a page of guest memory is sent again only when
  `src/kernel`'s dirty-page tracking says it was written
  (`RECOMP_NV2A_VK_CARD_VERTICES=0`: copied for every draw).
- Textures, surfaces and depth memory are compared with guest memory only after
  such a write, and a texture found once is remembered for the frame.
- The title's own strips and lists are drawn as they are, not as triangle lists.
- A clear writes guest memory only for a surface the title draws into itself.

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
| `RECOMP_RESOLUTION` | `RECOMP_NV2A_VK_SCALE` | nearest whole multiple of 480 lines, 1 to 4 |
| `RECOMP_NV2A_D3D11_SSAA=2` | `RECOMP_NV2A_VK_AA` | `ssaa4` |
| `RECOMP_NV2A_D3D11_ANISO` | `RECOMP_NV2A_VK_ANISO` | |
| `RECOMP_NV2A_D3D11_VSYNC=0` | `RECOMP_PRESENT_VSYNC` | `immediate`, else `fifo` |
| `RECOMP_WIDESCREEN=1` | `RECOMP_NV2A_VK_ASPECT` | `16:9`, else `4:3` |
| | `RECOMP_PRESENT_SMOOTHING` | `off`, `fxaa` or `smaa`: the settings window's "Edge smoothing" |

`RECOMP_NV2A_VK_STATS=1` logs what it drew and dropped.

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
