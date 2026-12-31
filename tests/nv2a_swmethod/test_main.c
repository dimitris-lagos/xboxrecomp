/*
 * NV2A software methods: the registers the title's GPU interrupt reads.
 *
 * XDK D3D's fence wait patches NO_OPERATION 5 into the push buffer and
 * sleeps until its interrupt handler sees software method 5. The handler
 * finds it in PGRAPH: TRAPPED_ADDR's method bits read 0x0100, NSOURCE is
 * non-zero, PGRAPH_INTR has NOTIFY or ERROR, and TRAPPED_DATA_LOW is the
 * parameter. It acks by writing PGRAPH_INTR back and returns what
 * PGRAPH_INTR reads afterwards; its DPC calls it again while that is
 * non-zero. So the write has to clear the bits it names. Against plain
 * memory it did not, and the DPC never left its loop.
 *
 * Driven here on a plain copy of the 4 KB page, the way the trap serves
 * it: the trap fills it (other registers left alone), the handler's access
 * sequence is replayed, and the trap ends when PGRAPH_INTR is clear and the
 * handler lets the FIFO go on: between the two it reads GPU state the push
 * buffer loaded, so the executor must not run yet. Also: a partial ack does not end it, a write to
 * another register is plain, byte accesses land where they should, and a
 * trap taken down unserved leaves no trace of itself.
 */
#include "kernel.h"

#include <stdio.h>
#include <string.h>

/* The runtime links against the lifted title's dispatch; a test has none. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

#define INTR        0x100u
#define NSOURCE     0x108u
#define STATUS      0x700u
#define TRAP_ADDR   0x704u
#define TRAP_DATA   0x708u
#define FIFO        0x720u
#define LATCH       0xB10u

/* What ServiceGrInterrupt does, with the software method it would call. */
static int xdk_service_gr(uint32_t *page, uint32_t *sw_method_param, uint32_t *returned)
{
    uint32_t intr, addr, nsrc;
    int over;

    xbox_Nv2aSwRegWrite(page, FIFO, 0, 4);
    intr = xbox_Nv2aSwRegRead(page, INTR, 4);
    addr = xbox_Nv2aSwRegRead(page, TRAP_ADDR, 4);
    nsrc = xbox_Nv2aSwRegRead(page, NSOURCE, 4);
    CHECK(xbox_Nv2aSwRegWrite(page, INTR, intr, 4) == 0,
          "the ack alone does not end the trap: the FIFO is stopped");
    *sw_method_param = 0;
    if (nsrc && (intr & 0x100001u) && !(nsrc & 0x40u) && (addr & 0x1FFCu) == 0x100u)
        *sw_method_param = xbox_Nv2aSwRegRead(page, TRAP_DATA, 4);
    over = xbox_Nv2aSwRegWrite(page, FIFO, 1, 4);
    *returned = xbox_Nv2aSwRegRead(page, INTR, 4);
    return over;
}

int main(void)
{
    static uint32_t page[1024];
    uint32_t param, ret;

    /* The trap, over a page with live state in it. */
    memset(page, 0, sizeof page);
    page[STATUS / 4] = 0;
    page[LATCH / 4] = 0x12345678u;
    xbox_Nv2aSwTrapFill(page, 0, 0x0100, 5);
    CHECK(xbox_Nv2aSwRegRead(page, TRAP_ADDR, 4) == 0x0100, "trapped method");
    CHECK(xbox_Nv2aSwRegRead(page, TRAP_DATA, 4) == 5, "trapped parameter");
    CHECK(xbox_Nv2aSwRegRead(page, NSOURCE, 4) != 0, "NSOURCE set");
    CHECK(xbox_Nv2aSwRegRead(page, INTR, 4) & 0x100000u, "PGRAPH_INTR ERROR set");
    CHECK(xbox_Nv2aSwRegRead(page, LATCH, 4) == 0x12345678u, "other registers kept");

    /* The XDK handler, once: it finds method 5, acks, and reads zero after. */
    CHECK(xdk_service_gr(page, &param, &ret) == 1, "restarting the FIFO after the ack ends the trap");
    CHECK(param == 5, "the handler sees software method 5 (got %u)", param);
    CHECK(ret == 0, "PGRAPH_INTR reads 0 after the ack, so the DPC loop ends (got 0x%08X)", ret);
    CHECK(xbox_Nv2aSwRegRead(page, FIFO, 4) == 1, "FIFO write is plain");

    /* The subchannel goes where TRAPPED_ADDR keeps it; the method bits stay. */
    memset(page, 0, sizeof page);
    xbox_Nv2aSwTrapFill(page, 5, 0x0100, 0x12E);
    CHECK((xbox_Nv2aSwRegRead(page, TRAP_ADDR, 4) & 0x1FFCu) == 0x0100, "method bits with subch 5");
    CHECK(((xbox_Nv2aSwRegRead(page, TRAP_ADDR, 4) >> 13) & 7u) == 5, "subchannel bits");

    /* Write-1-to-clear: only the named bits go, and only the last one acks. */
    memset(page, 0, sizeof page);
    page[INTR / 4] = 0x00100001u;
    page[FIFO / 4] = 1;                        /* a handler that leaves the FIFO alone */
    CHECK(xbox_Nv2aSwRegWrite(page, INTR, 0x00000001u, 4) == 0, "partial ack is not the ack");
    CHECK(xbox_Nv2aSwRegRead(page, INTR, 4) == 0x00100000u, "NOTIFY cleared, ERROR kept");
    CHECK(xbox_Nv2aSwRegWrite(page, INTR, 0, 4) == 0, "writing 0 clears nothing");
    CHECK(xbox_Nv2aSwRegRead(page, INTR, 4) == 0x00100000u, "still pending");
    CHECK(xbox_Nv2aSwRegWrite(page, INTR + 2, 0x10, 1) == 1, "byte write to bit 20 acks");
    CHECK(xbox_Nv2aSwRegRead(page, INTR, 4) == 0, "cleared by the byte write");
    CHECK(xbox_Nv2aSwRegWrite(page, INTR, 0xFFFFFFFFu, 4) == 0, "nothing pending: no second ack");

    /* Stopping and restarting the FIFO without an ack ends nothing, and a
     * second restart after the end is not a second end. */
    memset(page, 0, sizeof page);
    xbox_Nv2aSwTrapFill(page, 0, 0x0100, 9);
    CHECK(xbox_Nv2aSwRegWrite(page, FIFO, 0, 4) == 0, "stopping the FIFO");
    CHECK(xbox_Nv2aSwRegWrite(page, FIFO, 1, 4) == 0, "restarted without an ack: still pending");
    CHECK(xbox_Nv2aSwRegWrite(page, INTR, 0x00100000u, 4) == 1, "ack with the FIFO running ends it");
    CHECK(xbox_Nv2aSwRegWrite(page, FIFO, 1, 4) == 0, "no second end");

    /* Byte and word accesses to plain registers. */
    memset(page, 0, sizeof page);
    xbox_Nv2aSwRegWrite(page, LATCH + 1, 0xAB, 1);
    CHECK(xbox_Nv2aSwRegRead(page, LATCH, 4) == 0x0000AB00u, "byte write lands in its byte");
    CHECK(xbox_Nv2aSwRegRead(page, LATCH + 1, 1) == 0xAB, "byte read");
    xbox_Nv2aSwRegWrite(page, LATCH + 2, 0xBEEF, 2);
    CHECK(xbox_Nv2aSwRegRead(page, LATCH, 4) == 0xBEEFAB00u, "word write");

    /* A trap nobody served, taken down: no NSOURCE, no ERROR bit, the
     * registers the trap did not own as they were. */
    memset(page, 0, sizeof page);
    page[INTR / 4] = 0x00000001u;              /* someone else's pending bit */
    xbox_Nv2aSwTrapFill(page, 0, 0x0100, 5);
    xbox_Nv2aSwTrapClear(page);
    CHECK(xbox_Nv2aSwRegRead(page, INTR, 4) == 0x00000001u, "only the trap's bit taken down");
    CHECK(xbox_Nv2aSwRegRead(page, NSOURCE, 4) == 0, "NSOURCE cleared");

    if (fails)
        printf("%d check(s) failed\n", fails);
    else
        printf("nv2a_swmethod: all checks passed\n");
    return fails ? 1 : 0;
}
