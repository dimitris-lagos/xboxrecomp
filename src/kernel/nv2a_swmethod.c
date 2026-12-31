/*
 * nv2a_swmethod.c -- NV2A software methods, trapped to the title's GPU
 * interrupt handler.
 *
 * XDK D3D talks to its own interrupt handler through the GPU: it pushes a
 * NO_OPERATION (method 0x0100) whose parameter is non-zero, the GPU traps it
 * to PGRAPH's interrupt, and D3D's handler acts on the parameter. The one
 * that matters first is the fence wait. When D3D finds the GPU far behind a
 * fence it patches NO_OPERATION 5 into the push buffer at the fence and
 * sleeps on an event; only the handler, seeing software method 5, sets it.
 * The executor treated every software method but the swap as a no-op, so a
 * title that reached that path slept for good -- Forza Motorsport does, in
 * its first D3DDevice_SetTile during start-up.
 *
 * What the XDK handler does with the registers decides what they have to do:
 *
 *   ISR       PMC_INTR_EN_0 non-zero, else not ours; masks it, queues its DPC
 *   DPC       loops while a service routine returns non-zero:
 *               PMC_INTR_0 bit 12 (PGRAPH) -> ServiceGrInterrupt
 *   ServiceGrInterrupt
 *             PGRAPH_FIFO = 0; reads PGRAPH_INTR, TRAPPED_ADDR, NSOURCE;
 *             writes PGRAPH_INTR back (write-1-to-clear); with NSOURCE set
 *             and INTR's NOTIFY or ERROR bit, a trapped method 0x0100 goes
 *             to SoftwareMethod(TRAPPED_DATA_LOW); PGRAPH_FIFO = 1; returns
 *             PGRAPH_INTR as it reads afterwards.
 *
 * So PGRAPH_INTR must clear when it is written: against plain memory the
 * write-back leaves the bit up, the service routine returns it, and the DPC
 * loops forever. The register aperture is plain memory, though, and the
 * executor and the vblank write it directly. So the trap is only for its
 * own length: the PGRAPH page (0x400000-0x400FFF) is filled into a copy,
 * the trap registers are set in the copy, the page is made PAGE_NOACCESS and
 * the title's accesses are emulated against the copy (mmio_decode.h). It ends
 * when PGRAPH_INTR is clear and the FIFO runs: the copy goes back into the
 * page, the page becomes plain memory again and PMC_INTR_0's PGRAPH bit drops,
 * all before the handler's next access. The executor waits meanwhile, as the
 * GPU's FIFO does while its interrupt is pending or PGRAPH_FIFO is 0.
 *
 * PGRAPH_FIFO matters because the handler acks first and looks at the GPU's
 * state afterwards: software methods 7 and 9 take a register's offset and value
 * from the two clear-value registers (0x401A88, 0x40186C) the push buffer
 * loaded just before. Let go at the ack, the executor can have loaded the next
 * clear value by then, and the handler writes to a wild address. One
 * processor is enough to see it: waking the executor preempts the handler.
 *
 * The interrupt itself is delivered by the kernel timer thread, the way a
 * vblank is (kernel_bridge.c): it has a guest stack and runs the DPCs.
 *
 * Opt-in, with RECOMP_NV2A_SWMETHOD=1 and the executor on (RECOMP_PB_EXEC).
 * The swap (software method 1) keeps its own path (nv2a_flip_hold.h).
 * Windows only for now: the trap needs the VEH decoder; elsewhere the
 * switch reads as off.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "platform/host_time.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include "../platform/mmio_decode.h"
#endif

#define NV2A_REG_BASE          0xFD000000u
#define NV2A_PMC_INTR_0        0x00000100u
#define NV2A_PMC_INTR_PGRAPH   (1u << 12)
#define NV2A_PGRAPH_PAGE       0x00400000u     /* PGRAPH's first 4 KB of registers */

/* Offsets inside that page. */
#define PGRAPH_INTR            0x100u
#define PGRAPH_INTR_ERROR      (1u << 20)
#define PGRAPH_NSOURCE         0x108u
#define PGRAPH_NSOURCE_NOTIFICATION 1u
#define PGRAPH_TRAPPED_ADDR    0x704u
#define PGRAPH_TRAPPED_DATA    0x708u
#define PGRAPH_FIFO            0x720u
#define PGRAPH_FIFO_ACCESS     1u

/* ---- The register semantics, on a copy of the page (no platform code) ---- */

void xbox_Nv2aSwTrapFill(uint32_t *page, uint32_t subch, uint32_t method,
                         uint32_t param)
{
    page[PGRAPH_TRAPPED_ADDR / 4] = ((subch & 7u) << 13) | (method & 0x1FFCu);
    page[PGRAPH_TRAPPED_DATA / 4] = param;
    page[PGRAPH_NSOURCE / 4] = PGRAPH_NSOURCE_NOTIFICATION;
    page[PGRAPH_INTR / 4] |= PGRAPH_INTR_ERROR;
    /* Running until the handler stops it: a handler that never touches it
     * ends the trap with its ack. */
    page[PGRAPH_FIFO / 4] |= PGRAPH_FIFO_ACCESS;
}

/* The trap's registers taken down again: what a timed-out trap leaves. */
void xbox_Nv2aSwTrapClear(uint32_t *page)
{
    page[PGRAPH_INTR / 4] &= ~PGRAPH_INTR_ERROR;
    page[PGRAPH_NSOURCE / 4] = 0;
}

uint32_t xbox_Nv2aSwRegRead(const uint32_t *page, uint32_t off, int size)
{
    uint32_t v;

    off &= 0xFFFu;
    if (size == 4 && !(off & 3u))
        return page[off / 4];
    v = 0;
    memcpy(&v, (const uint8_t *)page + off,
           (size_t)(size > 4 || off + (uint32_t)size > 0x1000u ? 0 : size));
    return v;
}

/* Returns 1 when this write ends the trap: PGRAPH_INTR is clear and the FIFO
 * runs, and it was this write that made it so. */
int xbox_Nv2aSwRegWrite(uint32_t *page, uint32_t off, uint32_t val, int size)
{
    off &= 0xFFFu;
    if ((off & ~3u) == PGRAPH_INTR) {               /* write-1-to-clear */
        uint32_t was = page[PGRAPH_INTR / 4];

        if (size != 4)
            val = (val & (size == 1 ? 0xFFu : 0xFFFFu)) << ((off & 3u) * 8u);
        page[PGRAPH_INTR / 4] &= ~val;
        return was && !page[PGRAPH_INTR / 4] && (page[PGRAPH_FIFO / 4] & PGRAPH_FIFO_ACCESS);
    }
    if (size == 4 && off == PGRAPH_FIFO) {
        uint32_t was = page[PGRAPH_FIFO / 4];

        page[PGRAPH_FIFO / 4] = val;
        return !(was & PGRAPH_FIFO_ACCESS) && (val & PGRAPH_FIFO_ACCESS) && !page[PGRAPH_INTR / 4];
    }
    if (size == 4 && !(off & 3u))
        page[off / 4] = val;
    else if (size > 0 && size < 4 && off + (uint32_t)size <= 0x1000u)
        memcpy((uint8_t *)page + off, &val, (size_t)size);
    return 0;
}

#if defined(_WIN32)

enum { SWM_IDLE, SWM_RAISED, SWM_DELIVERED };

static uint32_t s_copy[1024];
static volatile LONG s_state = SWM_IDLE;
static SRWLOCK s_lock = SRWLOCK_INIT;
static HANDLE s_done;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static int s_over;                  /* set by the write callback, under s_lock */
static volatile LONG s_served, s_timeouts;

static uint32_t *pgraph_page(void)
{
    return (uint32_t *)XBOX_HOST_ADDR(NV2A_REG_BASE + NV2A_PGRAPH_PAGE);
}

static volatile LONG *pmc_intr(void)
{
    return (volatile LONG *)XBOX_HOST_ADDR(NV2A_REG_BASE + NV2A_PMC_INTR_0);
}

int xbox_Nv2aSwMethodEnabled(void)
{
    static volatile LONG on = -1;

    if (on < 0) {
        const char *e = getenv("RECOMP_NV2A_SWMETHOD");
        InterlockedExchange(&on, e && *e && strcmp(e, "0") ? 1 : 0);
    }
    return (int)on;
}

static BOOL CALLBACK swm_init(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o; (void)p; (void)c;
    s_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    return s_done != NULL;
}

/* Put the copy back and make the page plain memory again. Caller holds
 * s_lock. served: the handler is through; otherwise the trap's own registers
 * are taken out first. */
static void swm_release_locked(int served)
{
    DWORD old;

    if (s_state == SWM_IDLE)
        return;
    if (!served)
        xbox_Nv2aSwTrapClear(s_copy);
    VirtualProtect(pgraph_page(), 0x1000, PAGE_READWRITE, &old);
    memcpy(pgraph_page(), s_copy, sizeof s_copy);
    InterlockedAnd(pmc_intr(), (LONG)~NV2A_PMC_INTR_PGRAPH);
    InterlockedExchange(&s_state, SWM_IDLE);
    SetEvent(s_done);
}

int xbox_Nv2aSwMethodRaise(uint32_t subch, uint32_t method, uint32_t param,
                           uint32_t timeout_ms)
{
    DWORD old;
    int ok;

    if (!InitOnceExecuteOnce(&s_once, swm_init, NULL, NULL))
        return 0;
    AcquireSRWLockExclusive(&s_lock);
    memcpy(s_copy, pgraph_page(), sizeof s_copy);
    xbox_Nv2aSwTrapFill(s_copy, subch, method, param);
    ResetEvent(s_done);
    if (!VirtualProtect(pgraph_page(), 0x1000, PAGE_NOACCESS, &old)) {
        ReleaseSRWLockExclusive(&s_lock);
        return 0;
    }
    InterlockedExchange(&s_state, SWM_RAISED);
    InterlockedOr(pmc_intr(), (LONG)NV2A_PMC_INTR_PGRAPH);
    ReleaseSRWLockExclusive(&s_lock);

    xbox_KernelTimerStart();
    xbox_HostTimerWake();
    ok = WaitForSingleObject(s_done, timeout_ms) == WAIT_OBJECT_0;
    if (!ok) {
        AcquireSRWLockExclusive(&s_lock);
        swm_release_locked(0);
        ReleaseSRWLockExclusive(&s_lock);
        if (InterlockedIncrement(&s_timeouts) <= 3) {
            fprintf(stderr, "  [NV2A] software method %u (param 0x%08X) not served"
                            " within %u ms; dropped\n", param & 0x1Fu, param, timeout_ms);
            fflush(stderr);
        }
        return 0;
    }
    if (InterlockedIncrement(&s_served) <= 3) {
        fprintf(stderr, "  [NV2A] software method %u (param 0x%08X) served by the"
                        " title's GPU interrupt\n", param & 0x1Fu, param);
        fflush(stderr);
    }
    return 1;
}

/* Raised or being served: PMC_INTR_0's PGRAPH bit and the PGRAPH page belong
 * to the trap until the handler is through with it. A thread that keeps the
 * interrupt registers clear (nv2a_ack_busy_bits) leaves them alone meanwhile;
 * it did not need to while only the executor raised software methods and
 * waited inside the raise, but the pipeline's submit thread raises them now
 * with the decoder still running. */
int xbox_Nv2aSwMethodPending(void)
{
    return InterlockedCompareExchange(&s_state, 0, 0) != SWM_IDLE;
}

/* For a thread that writes the interrupt registers (nv2a_ack_busy_bits): 1
 * when no software method is in flight, and none can be raised until
 * xbox_Nv2aSwMethodIntrUnlock -- the raise protects the PGRAPH page under the
 * same lock. A check without it left a window between "not pending" and the
 * write, and a write into the page the raise had just trapped crashed (its
 * `lock and` is not an instruction the trap decodes). 0 means one is in
 * flight; nothing is held then. */
int xbox_Nv2aSwMethodIntrLock(void)
{
    AcquireSRWLockShared(&s_lock);
    if (InterlockedCompareExchange(&s_state, 0, 0) != SWM_IDLE) {
        ReleaseSRWLockShared(&s_lock);
        return 0;
    }
    return 1;
}

void xbox_Nv2aSwMethodIntrUnlock(void)
{
    ReleaseSRWLockShared(&s_lock);
}

int xbox_Nv2aSwMethodRaised(void)
{
    return InterlockedCompareExchange(&s_state, 0, 0) == SWM_RAISED;
}

void xbox_Nv2aSwMethodDelivering(int delivered)
{
    InterlockedCompareExchange(&s_state, delivered ? SWM_DELIVERED : SWM_RAISED,
                               delivered ? SWM_RAISED : SWM_DELIVERED);
}

static uint64_t swm_read(void *dev, uint32_t off, int size)
{
    (void)dev;
    return xbox_Nv2aSwRegRead(s_copy, off, size);
}

static void swm_write(void *dev, uint32_t off, uint64_t val, int size)
{
    (void)dev;
    if (xbox_Nv2aSwRegWrite(s_copy, off, (uint32_t)val, size))
        s_over = 1;
}

int xbox_Nv2aSwMethodFault(void *context, uint32_t va)
{
    uint32_t off = va - (NV2A_REG_BASE + NV2A_PGRAPH_PAGE);
    int ok;

    if (off >= 0x1000u)
        return 0;
    AcquireSRWLockExclusive(&s_lock);
    if (s_state == SWM_IDLE) {
        /* The page went back to plain memory while this access was on its
         * way here: run it again against the memory. */
        ReleaseSRWLockExclusive(&s_lock);
        return 1;
    }
    s_over = 0;
    ok = mmio_emulate((PCONTEXT)context, off, NULL, swm_read, swm_write);
    if (ok && s_over)
        swm_release_locked(1);
    ReleaseSRWLockExclusive(&s_lock);
    return ok;
}

#else   /* !_WIN32 */

int xbox_Nv2aSwMethodEnabled(void) { return 0; }
int xbox_Nv2aSwMethodRaise(uint32_t subch, uint32_t method, uint32_t param,
                           uint32_t timeout_ms)
{
    (void)subch; (void)method; (void)param; (void)timeout_ms;
    return 0;
}
int xbox_Nv2aSwMethodRaised(void) { return 0; }
int xbox_Nv2aSwMethodPending(void) { return 0; }
int xbox_Nv2aSwMethodIntrLock(void) { return 1; }
void xbox_Nv2aSwMethodIntrUnlock(void) { }
void xbox_Nv2aSwMethodDelivering(int delivered) { (void)delivered; }
int xbox_Nv2aSwMethodFault(void *context, uint32_t va)
{
    (void)context; (void)va;
    return 0;
}

#endif
