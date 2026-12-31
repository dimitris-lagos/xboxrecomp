#pragma once
/* What the GPU drew, for the title's own CPU code.
 *
 * On the console a render target is ordinary memory: a title draws into one,
 * locks it (D3D waits for the GPU) and reads the pixels. A GPU back end keeps
 * them on the host's card and guest memory never sees them, so such a title
 * compresses, saves or measures whatever the memory held before.
 *
 * nv2a_cpu_read() is for the place where the title is about to read: its
 * library's LockRect, after that has waited for the GPU. When the range holds
 * a colour surface the GPU drew since it was last handed over, the pixels are
 * written to guest memory in the surface's own layout and format, at the
 * guest's size whatever the internal resolution. Otherwise it returns after a
 * look at a short table. Nothing is read back unless it is called, and a title
 * that never calls it runs as before.
 *
 * Pages of the surface whose bytes the title changed after the GPU drew are
 * left as they are: the memory is the title's, or holds something else by now.
 *
 * Not covered: depth surfaces, and code that keeps the pointer of an old lock
 * and reads through it later without a new one. */
#include <stdint.h>

/* Follow the surfaces the GPU-level back end draws. Once, before the title
 * runs; RECOMP_NV2A_CPU_READ=0 leaves it off. */
void nv2a_cpu_read_init(void);

/* The title's thread is about to read [va, va + bytes) (any view of the
 * memory). Returns the number of surfaces written to guest memory, once they
 * are there; 0 when there was nothing to do or the executor did not answer.
 * Lets the guest CPU go while it waits. */
int nv2a_cpu_read(uint32_t va, uint32_t bytes);

/* For the executor's thread. pending: the requests posted so far, to be asked
 * before it reads DMA_PUT; serve: answer those, once it has executed up to
 * there. pass: new work is about to be executed, before which the title may
 * have written to any surface. */
uint32_t nv2a_cpu_read_pending(void);
void nv2a_cpu_read_serve(uint32_t requests);
void nv2a_cpu_read_pass(void);
