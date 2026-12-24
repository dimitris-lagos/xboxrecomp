/*
 * What the Vulkan renderer (../..) asks of the toolkit, as this runtime has it:
 * the interface it was written against, provided by ../nv2a_vk_host.c. What it
 * asks for and this runtime does not have (frame capture, page guards, flip
 * intervals, a pause of the performance log) is answered "no" here.
 */
#ifndef NV2A_BACKEND_SERVICES_H
#define NV2A_BACKEND_SERVICES_H

#include <stddef.h>
#include <stdint.h>
#include "nv2a_backend.h"
#include "nv2a_capture.h"
#include "nv2a_perf.h"
#include "guest_guard.h"
#include "../../../d3d/d3d8_swizzle.h"
#include "../../../platform/host_time.h"

ptrdiff_t xbox_GetMemoryOffset(void);
int  xbox_GuestMapped(uint32_t va, uint32_t bytes);
int  nv2a_guest_writable(uint32_t va, uint64_t bytes);
void nv2a_batch_report(void *to, uint64_t time, uint32_t pixels);

static inline volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
static inline void nv2a_pb_flip_interval_set(unsigned vblanks) { (void)vblanks; }
static inline unsigned nv2a_pb_flip_interval(void) { return 0; }

#endif
