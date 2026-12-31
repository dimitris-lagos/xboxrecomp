/* The renderer's marks of where a frame's time goes. This runtime measures
 * frames itself (src/video/frame_times.h), so the marks do nothing. */
#ifndef NV2A_PERF_H
#define NV2A_PERF_H

#include <stdint.h>

enum { NV2A_PERF_TITLE = 0, NV2A_PERF_HOLD, NV2A_PERF_WORK, NV2A_PERF_PIPELINES,
       NV2A_PERF_NEW_TEXTURES, NV2A_PERF_GPU, NV2A_PERF_BACK,
       NV2A_PERF_TRAP, NV2A_PERF_CHECKS, NV2A_PERF_UPLOADS, NV2A_PERF_SUBMIT, NV2A_PERF_VULKAN,
       NV2A_PERF_PHASES };
enum { NV2A_PERF_COMMANDS = 0, NV2A_PERF_DRAWS, NV2A_PERF_VERTICES, NV2A_PERF_TEXTURES,
       NV2A_PERF_PARTS };

#define nv2a_perf_phase_is NV2A_PERF_TITLE
static inline int  nv2a_perf_phase(int phase) { return phase; }
static inline int  nv2a_perf_phase_of_work(int phase) { return phase; }
static inline int  nv2a_perf_part(int part) { return part; }
static inline uint32_t nv2a_perf_frame_open(void) { return 0; }
static inline void nv2a_perf_gpu(uint32_t frame, double ms) { (void)frame; (void)ms; }
static inline void nv2a_perf_gpu_window(uint32_t frame, double ms) { (void)frame; (void)ms; }
static inline void nv2a_perf_vulkan(uint32_t frame, double ms, double behind)
{
    (void)frame; (void)ms; (void)behind;
}
static inline uint64_t nv2a_perf_flip_ns(void) { return 0; }
/* How long the GPU was busy with n submissions, from when each began and ended, in
 * its clock's ticks; two at the same time count once (nv2a_vk_host.c). Any thread. */
#define NV2A_PERF_BUSY 256u
uint64_t nv2a_perf_gpu_ticks(const uint64_t *t, uint32_t n);
static inline void nv2a_perf_shown(uint32_t frame) { (void)frame; }
static inline void nv2a_perf_sent(void) { }

#endif
