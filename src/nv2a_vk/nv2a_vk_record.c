/* The ring of commands and the thread that makes them (nv2a_vk_record.h). */
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include "platform/win32_compat.h"
#endif
#include "nv2a_vk_record.h"
#include "nv2a_vk_present.h"
#include "kernel/nv2a_perf.h"
#include "platform/host_log.h"

/* ---- the ring ------------------------------------------------------------ */

#define RING_BYTES (4u << 20)
#define DRAWS 64u               /* handed over at least so often */
#define LOOK_NS 50000u          /* either side looks for so long before it sleeps */

/* An entry is a Head, the command's own structure and what that points to, in one
 * piece, so its pointers are right from the start. Positions only grow. */
typedef struct { uint32_t op, bytes; } Head;
#define ROUND(n) (((n) + 7) & ~(size_t)7)

static struct {
    uint8_t *base;
    uint64_t size;                      /* a power of two */
    int on;                             /* the executor's, as all down to `line` */
    uint64_t at, given;                 /* written; and handed over */
    uint64_t past;                      /* the thread is past it, when last looked */
    uint32_t draws;                     /* since the last hand-over */
    Nv2aVkRecordStats stats;
    uint8_t line[64];
    volatile LONGLONG ready, done;      /* handed over; and made */
    volatile LONGLONG busy_ns;
    volatile LONG asleep, waiting, failed;
    HANDLE more, less;                  /* wake the thread, and the executor */
    uint32_t seed;
} r = { .size = RING_BYTES };

enum {
    SKIP, RESET_POOL, BEGIN, END, SUBMIT, SHOW,
    RESET_QUERIES, TIMESTAMP, BEGIN_QUERY, END_QUERY,
    BARRIER, BUFFERS, FROM_BUFFER, TO_BUFFER, COPY, BLIT, RESOLVE, CLEAR_DEPTH,
    BEGIN_RENDERING, END_RENDERING, CLEAR_ATTACHMENTS,
    BIND_PIPELINE, BIND_SETS, PUSH, BIND_VERTICES, BIND_INDICES, DRAW_INDEXED, DRAW,
    VIEWPORT, SCISSOR, BLEND_CONSTANTS, LINE_WIDTH, CULL, TOPOLOGY, FRONT, DEPTH_TEST, DEPTH_WRITE,
    DEPTH_OP, BIAS_ON, BIAS, STENCIL_TEST, STENCIL_OP, STENCIL_COMPARE, STENCIL_WRITE,
    STENCIL_REF, COLOR_BLEND, CALL
};

/* Not the runtime's clock, which may be a title's or a test's. */
static uint64_t now_ns(void)
{
    static LARGE_INTEGER each;
    LARGE_INTEGER t;

    if (!each.QuadPart)
        QueryPerformanceFrequency(&each);
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * (1e9 / (double)each.QuadPart));
}

static uint64_t look(volatile LONGLONG *v)
{
    return (uint64_t)InterlockedCompareExchange64(v, 0, 0);
}

static void hand_over(void)
{
    r.draws = 0;
    if (r.given == r.at)
        return;
    r.given = r.at;
    InterlockedExchange64(&r.ready, (LONGLONG)r.at);
    if (InterlockedCompareExchange(&r.asleep, 0, 0))    /* looked at after `ready` */
        SetEvent(r.more);
}

/* Until the thread is past `mark`, which was handed over. */
static void wait_for(uint64_t mark)
{
    int phase = nv2a_perf_phase(NV2A_PERF_VULKAN);
    uint64_t from = now_ns();

    while ((r.past = look(&r.done)) < mark) {
        if (now_ns() - from < LOOK_NS) {
            YieldProcessor();
            continue;
        }
        InterlockedExchange(&r.waiting, 1);
        if (look(&r.done) < mark)
            WaitForSingleObject(r.less, INFINITE);
        InterlockedExchange(&r.waiting, 0);
    }
    r.stats.wait_ns += now_ns() - from;
    nv2a_perf_phase(phase);
}

uint64_t nv2a_vk_record_mark(void) { return r.at; }

void nv2a_vk_record_reach(uint64_t mark)
{
    if (r.past >= mark)
        return;
    if (r.given < mark)
        hand_over();
    if ((r.past = look(&r.done)) >= mark)
        return;
    r.stats.waited++;
    wait_for(mark);
}

void nv2a_vk_record_drain(void) { nv2a_vk_record_reach(r.at); }

/* Room for an entry. NULL: the command is to be made at once, all before it is. */
static void *put(uint32_t op, size_t bytes)
{
    const uint64_t need = ROUND(sizeof(Head) + bytes);
    uint64_t left, skip, end;
    Head *h;

    if (!r.on)
        return NULL;
    if (need > r.size / 2) {
        nv2a_vk_record_drain();
        return NULL;
    }
    left = r.size - (r.at & (r.size - 1));
    skip = left < need ? left : 0;              /* in one piece: from the ring's start */
    end = r.at + skip + need;
    if (end - r.past > r.size && end - (r.past = look(&r.done)) > r.size) {
        hand_over();
        r.stats.full++;
        wait_for(end - r.size);
    }
    if (skip) {
        h = (Head *)(r.base + (r.at & (r.size - 1)));
        h->op = SKIP;
        h->bytes = (uint32_t)skip;
        r.at += skip;
    }
    h = (Head *)(r.base + (r.at & (r.size - 1)));
    h->op = op;
    h->bytes = (uint32_t)need;
    r.at = end;
    r.stats.bytes += need;
    return h + 1;
}

/* ---- the commands -------------------------------------------------------- */

typedef struct { VkCommandBuffer cmd; uint32_t v[5]; } Words;       /* small numbers */
typedef struct { VkCommandBuffer cmd; float v[4]; } Floats;
typedef struct { VkDevice dev; VkCommandPool pool; VkCommandPoolResetFlags flags; } ResetPool;
typedef struct {
    VkQueue queue;
    VkCommandBuffer cmd[2];
    uint32_t cmds;
    VkSemaphore timeline;
    uint64_t number;
    VkFence fence;
    uint32_t frame;             /* nv2a_perf.h's, open then */
} Submit;
typedef struct { uint64_t number, at; int picture; uint32_t rows, frame; } Show;
typedef struct {
    VkCommandBuffer cmd;
    VkQueryPool pool;
    VkPipelineStageFlags2 stage;
    uint32_t first, n;
} Query;
typedef struct { VkCommandBuffer cmd; VkDependencyInfo info; } Barrier;
typedef struct {                /* between two of these, whichever they are */
    VkCommandBuffer cmd;
    VkBuffer buffer;
    VkImage from, to;
    VkImageLayout from_layout, to_layout;
    VkFilter filter;
    uint32_t n;
    const void *regions;
} Copy;
typedef struct {
    VkCommandBuffer cmd;
    VkBuffer from, to;
    uint32_t n;
    const VkBufferCopy *regions;
} Buffers;
typedef struct {
    VkCommandBuffer cmd;
    VkImage image;
    VkImageLayout layout;
    VkClearDepthStencilValue value;
    uint32_t n;
    const VkImageSubresourceRange *ranges;
} ClearDepth;
typedef struct { VkCommandBuffer cmd; VkRenderingInfo info; } Rendering;
typedef struct {
    VkCommandBuffer cmd;
    uint32_t n, rects;
    const VkClearAttachment *at;
    const VkClearRect *rect;
} ClearAttachments;
typedef struct { VkCommandBuffer cmd; VkPipeline pipe; VkPipelineBindPoint point; } Pipe;
typedef struct {
    VkCommandBuffer cmd;
    VkPipelineLayout layout;
    VkPipelineBindPoint point;
    uint32_t first, n, offsets;
    const VkDescriptorSet *sets;
    const uint32_t *offset;
} Sets;
typedef struct {
    VkCommandBuffer cmd;
    VkPipelineLayout layout;
    VkShaderStageFlags stages;
    uint32_t at, bytes;
    const void *values;
} Push;
typedef struct {
    VkCommandBuffer cmd;
    uint32_t first, n;
    const VkBuffer *buffers;
    const VkDeviceSize *at;
} Vertices;
typedef struct { VkCommandBuffer cmd; VkBuffer buffer; VkDeviceSize at; VkIndexType type; } Indices;
typedef struct { VkCommandBuffer cmd; uint32_t first, n; const void *values; } Rects;
typedef struct {
    VkCommandBuffer cmd;
    VkBool32 on;
    VkColorComponentFlags mask;
    VkColorBlendEquationEXT e;
} Blend;

typedef struct {
    VkCommandBuffer cmd;
    void (*make)(VkCommandBuffer, const void *);
    const void *data;
} Call;

static void submit(const Submit *a)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkTimelineSemaphoreSubmitInfo ti = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    VkResult done;

    si.pNext = &ti;
    si.commandBufferCount = a->cmds;
    si.pCommandBuffers = a->cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &a->timeline;
    ti.signalSemaphoreValueCount = 1;
    ti.pSignalSemaphoreValues = &a->number;
    nv2a_vk_present_lock(0);
    done = vkQueueSubmit(a->queue, 1, &si, a->fence);
    nv2a_vk_present_unlock(0);
    if (done != VK_SUCCESS && !InterlockedExchange(&r.failed, 1))
        xbox_HostLog("[NV2A-VK] the device is lost (0x%X)\n", (unsigned)done);
}

static void show(const Show *a)
{
    if (nv2a_vk_record_failed())
        nv2a_vk_present_drop(a->picture);
    else
        nv2a_vk_present_show(a->picture, a->number, a->rows, a->frame);
}

static void make(uint32_t op, const void *entry)
{
    const Words *w = (const Words *)entry;
    const Floats *f = (const Floats *)entry;

    switch (op) {
    case RESET_POOL: {
        const ResetPool *a = (const ResetPool *)entry;
        vkResetCommandPool(a->dev, a->pool, a->flags);
        break;
    }
    case BEGIN: {
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = w->v[0];
        vkBeginCommandBuffer(w->cmd, &bi);
        break;
    }
    case END:       vkEndCommandBuffer(w->cmd); break;
    case SUBMIT:    submit((const Submit *)entry); break;
    case SHOW:      show((const Show *)entry); break;
    case CALL: {
        const Call *a = (const Call *)entry;
        a->make(a->cmd, a->data);
        break;
    }
    case RESET_QUERIES: {
        const Query *a = (const Query *)entry;
        vkCmdResetQueryPool(a->cmd, a->pool, a->first, a->n);
        break;
    }
    case TIMESTAMP: {
        const Query *a = (const Query *)entry;
        vkCmdWriteTimestamp2(a->cmd, a->stage, a->pool, a->first);
        break;
    }
    case BEGIN_QUERY: {
        const Query *a = (const Query *)entry;
        vkCmdBeginQuery(a->cmd, a->pool, a->first, a->n);
        break;
    }
    case END_QUERY: {
        const Query *a = (const Query *)entry;
        vkCmdEndQuery(a->cmd, a->pool, a->first);
        break;
    }
    case BARRIER: {
        const Barrier *a = (const Barrier *)entry;
        vkCmdPipelineBarrier2(a->cmd, &a->info);
        break;
    }
    case BUFFERS: {
        const Buffers *a = (const Buffers *)entry;
        vkCmdCopyBuffer(a->cmd, a->from, a->to, a->n, a->regions);
        break;
    }
    case FROM_BUFFER: {
        const Copy *a = (const Copy *)entry;
        vkCmdCopyBufferToImage(a->cmd, a->buffer, a->to, a->to_layout, a->n,
                               (const VkBufferImageCopy *)a->regions);
        break;
    }
    case TO_BUFFER: {
        const Copy *a = (const Copy *)entry;
        vkCmdCopyImageToBuffer(a->cmd, a->from, a->from_layout, a->buffer, a->n,
                               (const VkBufferImageCopy *)a->regions);
        break;
    }
    case COPY: {
        const Copy *a = (const Copy *)entry;
        vkCmdCopyImage(a->cmd, a->from, a->from_layout, a->to, a->to_layout, a->n,
                       (const VkImageCopy *)a->regions);
        break;
    }
    case BLIT: {
        const Copy *a = (const Copy *)entry;
        vkCmdBlitImage(a->cmd, a->from, a->from_layout, a->to, a->to_layout, a->n,
                       (const VkImageBlit *)a->regions, a->filter);
        break;
    }
    case RESOLVE: {
        const Copy *a = (const Copy *)entry;
        vkCmdResolveImage(a->cmd, a->from, a->from_layout, a->to, a->to_layout, a->n,
                          (const VkImageResolve *)a->regions);
        break;
    }
    case CLEAR_DEPTH: {
        const ClearDepth *a = (const ClearDepth *)entry;
        vkCmdClearDepthStencilImage(a->cmd, a->image, a->layout, &a->value, a->n, a->ranges);
        break;
    }
    case BEGIN_RENDERING: {
        const Rendering *a = (const Rendering *)entry;
        vkCmdBeginRendering(a->cmd, &a->info);
        break;
    }
    case END_RENDERING: vkCmdEndRendering(w->cmd); break;
    case CLEAR_ATTACHMENTS: {
        const ClearAttachments *a = (const ClearAttachments *)entry;
        vkCmdClearAttachments(a->cmd, a->n, a->at, a->rects, a->rect);
        break;
    }
    case BIND_PIPELINE: {
        const Pipe *a = (const Pipe *)entry;
        vkCmdBindPipeline(a->cmd, a->point, a->pipe);
        break;
    }
    case BIND_SETS: {
        const Sets *a = (const Sets *)entry;
        vkCmdBindDescriptorSets(a->cmd, a->point, a->layout, a->first, a->n, a->sets,
                                a->offsets, a->offset);
        break;
    }
    case PUSH: {
        const Push *a = (const Push *)entry;
        vkCmdPushConstants(a->cmd, a->layout, a->stages, a->at, a->bytes, a->values);
        break;
    }
    case BIND_VERTICES: {
        const Vertices *a = (const Vertices *)entry;
        vkCmdBindVertexBuffers(a->cmd, a->first, a->n, a->buffers, a->at);
        break;
    }
    case BIND_INDICES: {
        const Indices *a = (const Indices *)entry;
        vkCmdBindIndexBuffer(a->cmd, a->buffer, a->at, a->type);
        break;
    }
    case DRAW_INDEXED:
        vkCmdDrawIndexed(w->cmd, w->v[0], w->v[1], w->v[2], (int32_t)w->v[3], w->v[4]);
        break;
    case DRAW:      vkCmdDraw(w->cmd, w->v[0], w->v[1], w->v[2], w->v[3]); break;
    case VIEWPORT: {
        const Rects *a = (const Rects *)entry;
        vkCmdSetViewport(a->cmd, a->first, a->n, (const VkViewport *)a->values);
        break;
    }
    case SCISSOR: {
        const Rects *a = (const Rects *)entry;
        vkCmdSetScissor(a->cmd, a->first, a->n, (const VkRect2D *)a->values);
        break;
    }
    case BLEND_CONSTANTS: vkCmdSetBlendConstants(f->cmd, f->v); break;
    case LINE_WIDTH:    vkCmdSetLineWidth(f->cmd, f->v[0]); break;
    case CULL:          vkCmdSetCullMode(w->cmd, w->v[0]); break;
    case TOPOLOGY:      vkCmdSetPrimitiveTopology(w->cmd, (VkPrimitiveTopology)w->v[0]); break;
    case FRONT:         vkCmdSetFrontFace(w->cmd, (VkFrontFace)w->v[0]); break;
    case DEPTH_TEST:    vkCmdSetDepthTestEnable(w->cmd, w->v[0]); break;
    case DEPTH_WRITE:   vkCmdSetDepthWriteEnable(w->cmd, w->v[0]); break;
    case DEPTH_OP:      vkCmdSetDepthCompareOp(w->cmd, (VkCompareOp)w->v[0]); break;
    case BIAS_ON:       vkCmdSetDepthBiasEnable(w->cmd, w->v[0]); break;
    case BIAS:          vkCmdSetDepthBias(f->cmd, f->v[0], f->v[1], f->v[2]); break;
    case STENCIL_TEST:  vkCmdSetStencilTestEnable(w->cmd, w->v[0]); break;
    case STENCIL_OP:
        vkCmdSetStencilOp(w->cmd, w->v[0], (VkStencilOp)w->v[1], (VkStencilOp)w->v[2],
                          (VkStencilOp)w->v[3], (VkCompareOp)w->v[4]);
        break;
    case STENCIL_COMPARE: vkCmdSetStencilCompareMask(w->cmd, w->v[0], w->v[1]); break;
    case STENCIL_WRITE: vkCmdSetStencilWriteMask(w->cmd, w->v[0], w->v[1]); break;
    case STENCIL_REF:   vkCmdSetStencilReference(w->cmd, w->v[0], w->v[1]); break;
    case COLOR_BLEND: {
        const Blend *a = (const Blend *)entry;
        vkCmdSetColorBlendEnableEXT(a->cmd, 0, 1, &a->on);
        vkCmdSetColorBlendEquationEXT(a->cmd, 0, 1, &a->e);
        vkCmdSetColorWriteMaskEXT(a->cmd, 0, 1, &a->mask);
        break;
    }
    }
}

/* ---- the thread ---------------------------------------------------------- */

/* What a submission took from the one before, and how late its picture is told of. */
static void account(uint32_t op, const void *entry, uint64_t *from, uint64_t *work)
{
    uint64_t now;

    if (op != SUBMIT && op != SHOW)
        return;
    now = now_ns();
    if (op == SHOW) {
        nv2a_perf_vulkan(((const Show *)entry)->frame, 0.0,
                         (double)(now - ((const Show *)entry)->at) / 1e6);
        return;
    }
    *work += now - *from;
    *from = now;
    nv2a_perf_vulkan(((const Submit *)entry)->frame, (double)*work / 1e6, 0.0);
    InterlockedExchange64(&r.busy_ns, r.busy_ns + (LONGLONG)*work);
    *work = 0;
}

static void made(uint64_t at)
{
    InterlockedExchange64(&r.done, (LONGLONG)at);
    if (InterlockedCompareExchange(&r.waiting, 0, 0))
        SetEvent(r.less);
}

static void test_delay(void)
{
    r.seed = r.seed * 1664525u + 1013904223u;
    if (r.seed >> 26 == 0) {                    /* one command in 64 */
        uint64_t from = now_ns();

        while (now_ns() - from < (r.seed >> 8 & 0xFF) * 1000u)
            YieldProcessor();
    }
}

static DWORD WINAPI record_thread(LPVOID unused)
{
    uint64_t at = 0, told = 0, work = 0;

    (void)unused;
    for (;;) {
        uint64_t from = now_ns(), to;

        while ((to = look(&r.ready)) == at) {
            if (now_ns() - from < LOOK_NS) {
                YieldProcessor();
                continue;
            }
            InterlockedExchange(&r.asleep, 1);
            if (look(&r.ready) == at)           /* looked at after `asleep`: hand_over() */
                WaitForSingleObject(r.more, INFINITE);
            InterlockedExchange(&r.asleep, 0);
        }
        from = now_ns();
        while (at != to) {
            const Head *h = (const Head *)(r.base + (at & (r.size - 1)));

            if (r.seed)
                test_delay();
            make(h->op, h + 1);
            account(h->op, h + 1, &from, &work);
            at += h->bytes;
            if (at - told >= r.size / 64 || at == to)
                made(told = at);
        }
        work += now_ns() - from;
    }
}

void nv2a_vk_record_use(int ring)
{
    static int tried;

    if (ring && !tried) {
        HANDLE th = NULL;

        tried = 1;
        r.base = (uint8_t *)malloc((size_t)r.size);
        r.more = CreateEventA(NULL, FALSE, FALSE, NULL);
        r.less = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (r.base && r.more && r.less)
            th = CreateThread(NULL, 0, record_thread, NULL, 0, NULL);
        if (th) {
            CloseHandle(th);
        } else {
            free(r.base);
            r.base = NULL;
        }
        xbox_HostLog("[NV2A-VK] Vulkan commands %s\n", th ? "on a thread of their own"
                     : "stay on the executor's thread: no other could be started");
    }
    ring = ring && r.base;
    if (r.on && !ring)
        nv2a_vk_record_drain();
    r.on = ring;
}

int nv2a_vk_record_ring(void) { return r.on; }
int nv2a_vk_record_failed(void) { return InterlockedCompareExchange(&r.failed, 0, 0) != 0; }

void nv2a_vk_record_stats(Nv2aVkRecordStats *out)
{
    *out = r.stats;
    out->busy_ns = look(&r.busy_ns);
}

void nv2a_vk_record_test(uint32_t bytes, uint32_t seed)
{
    if (r.base)
        return;
    r.size = bytes ? bytes : RING_BYTES;
    r.seed = seed;
}

/* ---- to be made, or now -------------------------------------------------- */

/* `a`, of type T: in the ring, or here for now(). */
#define ENTRY(T, op, more) \
    T here, *a = (T *)put(op, ROUND(sizeof(T)) + (more)); \
    const int now = !a; \
    if (now) \
        a = &here
#define MAKE(op) do { if (now) make(op, a); } while (0)

/* What an entry points to: beside it, or where the caller has it. */
static const void *beside(int now, uint8_t **to, const void *from, size_t bytes)
{
    uint8_t *at = *to;

    if (now || !from || !bytes)
        return from;
    memcpy(at, from, bytes);
    *to = at + ROUND(bytes);
    return at;
}
#define AFTER(a) ((uint8_t *)(a) + ROUND(sizeof *(a)))

static void words(uint32_t op, VkCommandBuffer cmd, uint32_t v0, uint32_t v1, uint32_t v2,
                  uint32_t v3, uint32_t v4)
{
    ENTRY(Words, op, 0);

    a->cmd = cmd;
    a->v[0] = v0;
    a->v[1] = v1;
    a->v[2] = v2;
    a->v[3] = v3;
    a->v[4] = v4;
    MAKE(op);
}

static void floats(uint32_t op, VkCommandBuffer cmd, float v0, float v1, float v2, float v3)
{
    ENTRY(Floats, op, 0);

    a->cmd = cmd;
    a->v[0] = v0;
    a->v[1] = v1;
    a->v[2] = v2;
    a->v[3] = v3;
    MAKE(op);
}

static void query(uint32_t op, VkCommandBuffer cmd, VkQueryPool pool, VkPipelineStageFlags2 stage,
                  uint32_t first, uint32_t n)
{
    ENTRY(Query, op, 0);

    a->cmd = cmd;
    a->pool = pool;
    a->stage = stage;
    a->first = first;
    a->n = n;
    MAKE(op);
}

void recResetCommandPool(VkDevice dev, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
    ENTRY(ResetPool, RESET_POOL, 0);

    a->dev = dev;
    a->pool = pool;
    a->flags = flags;
    MAKE(RESET_POOL);
}

void recBeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info)
{
    words(BEGIN, cmd, info->flags, 0, 0, 0, 0);
}

void recEndCommandBuffer(VkCommandBuffer cmd) { words(END, cmd, 0, 0, 0, 0, 0); }

void nv2a_vk_record_submit(VkQueue queue, const VkCommandBuffer cmd[2], uint32_t cmds,
                           VkSemaphore timeline, uint64_t number, VkFence fence)
{
    ENTRY(Submit, SUBMIT, 0);

    a->queue = queue;
    a->cmd[0] = cmds > 0 ? cmd[0] : VK_NULL_HANDLE;
    a->cmd[1] = cmds > 1 ? cmd[1] : VK_NULL_HANDLE;
    a->cmds = cmds;
    a->timeline = timeline;
    a->number = number;
    a->fence = fence;
    a->frame = nv2a_perf_frame_open();
    MAKE(SUBMIT);
    hand_over();
}

void nv2a_vk_record_show(int picture, uint64_t number, uint32_t rows, uint32_t frame)
{
    ENTRY(Show, SHOW, 0);

    a->number = number;
    a->at = now ? 0 : now_ns();
    a->picture = picture;
    a->rows = rows;
    a->frame = frame;
    MAKE(SHOW);
    hand_over();
}

void recCmdResetQueryPool(VkCommandBuffer cmd, VkQueryPool pool, uint32_t first, uint32_t n)
{
    query(RESET_QUERIES, cmd, pool, 0, first, n);
}

void recCmdWriteTimestamp2(VkCommandBuffer cmd, VkPipelineStageFlags2 stage, VkQueryPool pool,
                           uint32_t which)
{
    query(TIMESTAMP, cmd, pool, stage, which, 0);
}

void recCmdBeginQuery(VkCommandBuffer cmd, VkQueryPool pool, uint32_t which,
                      VkQueryControlFlags flags)
{
    query(BEGIN_QUERY, cmd, pool, 0, which, flags);
}

void recCmdEndQuery(VkCommandBuffer cmd, VkQueryPool pool, uint32_t which)
{
    query(END_QUERY, cmd, pool, 0, which, 0);
}

void recCmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo *info)
{
    const size_t memory = info->memoryBarrierCount * sizeof *info->pMemoryBarriers;
    const size_t buffers = info->bufferMemoryBarrierCount * sizeof *info->pBufferMemoryBarriers;
    const size_t images = info->imageMemoryBarrierCount * sizeof *info->pImageMemoryBarriers;
    ENTRY(Barrier, BARRIER, ROUND(memory) + ROUND(buffers) + ROUND(images));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->info = *info;
    a->info.pMemoryBarriers = (const VkMemoryBarrier2 *)
        beside(now, &to, info->pMemoryBarriers, memory);
    a->info.pBufferMemoryBarriers = (const VkBufferMemoryBarrier2 *)
        beside(now, &to, info->pBufferMemoryBarriers, buffers);
    a->info.pImageMemoryBarriers = (const VkImageMemoryBarrier2 *)
        beside(now, &to, info->pImageMemoryBarriers, images);
    MAKE(BARRIER);
}

static void copy(uint32_t op, VkCommandBuffer cmd, VkBuffer buffer, VkImage from,
                 VkImageLayout from_layout, VkImage to, VkImageLayout to_layout, uint32_t n,
                 const void *regions, size_t each, VkFilter filter)
{
    ENTRY(Copy, op, ROUND(n * each));
    uint8_t *after = AFTER(a);

    a->cmd = cmd;
    a->buffer = buffer;
    a->from = from;
    a->from_layout = from_layout;
    a->to = to;
    a->to_layout = to_layout;
    a->filter = filter;
    a->n = n;
    a->regions = beside(now, &after, regions, n * each);
    MAKE(op);
}

void recCmdCopyBuffer(VkCommandBuffer cmd, VkBuffer from, VkBuffer to, uint32_t n,
                      const VkBufferCopy *regions)
{
    ENTRY(Buffers, BUFFERS, n * sizeof *regions);
    uint8_t *data = AFTER(a);

    a->cmd = cmd;
    a->from = from;
    a->to = to;
    a->n = n;
    a->regions = (const VkBufferCopy *)beside(now, &data, regions, n * sizeof *regions);
    MAKE(BUFFERS);
}

void recCmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer from, VkImage to, VkImageLayout layout,
                             uint32_t n, const VkBufferImageCopy *regions)
{
    copy(FROM_BUFFER, cmd, from, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, to, layout, n, regions,
         sizeof *regions, VK_FILTER_NEAREST);
}

void recCmdCopyImageToBuffer(VkCommandBuffer cmd, VkImage from, VkImageLayout layout, VkBuffer to,
                             uint32_t n, const VkBufferImageCopy *regions)
{
    copy(TO_BUFFER, cmd, to, from, layout, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, n, regions,
         sizeof *regions, VK_FILTER_NEAREST);
}

void recCmdCopyImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout, VkImage to,
                     VkImageLayout to_layout, uint32_t n, const VkImageCopy *regions)
{
    copy(COPY, cmd, VK_NULL_HANDLE, from, from_layout, to, to_layout, n, regions,
         sizeof *regions, VK_FILTER_NEAREST);
}

void recCmdBlitImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout, VkImage to,
                     VkImageLayout to_layout, uint32_t n, const VkImageBlit *regions,
                     VkFilter filter)
{
    copy(BLIT, cmd, VK_NULL_HANDLE, from, from_layout, to, to_layout, n, regions,
         sizeof *regions, filter);
}

void recCmdResolveImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout, VkImage to,
                        VkImageLayout to_layout, uint32_t n, const VkImageResolve *regions)
{
    copy(RESOLVE, cmd, VK_NULL_HANDLE, from, from_layout, to, to_layout, n, regions,
         sizeof *regions, VK_FILTER_NEAREST);
}

void recCmdClearDepthStencilImage(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
                                  const VkClearDepthStencilValue *value, uint32_t n,
                                  const VkImageSubresourceRange *ranges)
{
    ENTRY(ClearDepth, CLEAR_DEPTH, ROUND(n * sizeof *ranges));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->image = image;
    a->layout = layout;
    a->value = *value;
    a->n = n;
    a->ranges = (const VkImageSubresourceRange *)beside(now, &to, ranges, n * sizeof *ranges);
    MAKE(CLEAR_DEPTH);
}

/* The list whose pass is open. A pass begun inside another is not allowed, and a
 * driver may keep the outer one's bounds without a word: say so. */
static VkCommandBuffer s_open;

void recCmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo *info)
{
    const size_t one = sizeof(VkRenderingAttachmentInfo);
    ENTRY(Rendering, BEGIN_RENDERING, (info->colorAttachmentCount + 2) * ROUND(one));
    uint8_t *to = AFTER(a);
    static int said;

    if (s_open == cmd && said++ < 8)
        xbox_HostLog("[NV2A-VK] FAULT: a pass of %u x %u is begun inside another\n",
                     info->renderArea.extent.width, info->renderArea.extent.height);
    s_open = cmd;
    a->cmd = cmd;
    a->info = *info;
    a->info.pColorAttachments = (const VkRenderingAttachmentInfo *)
        beside(now, &to, info->pColorAttachments, info->colorAttachmentCount * one);
    a->info.pDepthAttachment = (const VkRenderingAttachmentInfo *)
        beside(now, &to, info->pDepthAttachment, one);
    a->info.pStencilAttachment = (const VkRenderingAttachmentInfo *)
        beside(now, &to, info->pStencilAttachment, one);
    MAKE(BEGIN_RENDERING);
}

void recCmdEndRendering(VkCommandBuffer cmd)
{
    s_open = VK_NULL_HANDLE;
    words(END_RENDERING, cmd, 0, 0, 0, 0, 0);
    hand_over();
}

void recCmdClearAttachments(VkCommandBuffer cmd, uint32_t n, const VkClearAttachment *at,
                            uint32_t rects, const VkClearRect *rect)
{
    ENTRY(ClearAttachments, CLEAR_ATTACHMENTS,
          ROUND(n * sizeof *at) + ROUND(rects * sizeof *rect));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->n = n;
    a->rects = rects;
    a->at = (const VkClearAttachment *)beside(now, &to, at, n * sizeof *at);
    a->rect = (const VkClearRect *)beside(now, &to, rect, rects * sizeof *rect);
    MAKE(CLEAR_ATTACHMENTS);
}

void recCmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipeline pipe)
{
    ENTRY(Pipe, BIND_PIPELINE, 0);

    a->cmd = cmd;
    a->point = point;
    a->pipe = pipe;
    MAKE(BIND_PIPELINE);
}

void recCmdBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint point,
                              VkPipelineLayout layout, uint32_t first, uint32_t n,
                              const VkDescriptorSet *sets, uint32_t offsets,
                              const uint32_t *offset)
{
    ENTRY(Sets, BIND_SETS, ROUND(n * sizeof *sets) + ROUND(offsets * sizeof *offset));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->layout = layout;
    a->point = point;
    a->first = first;
    a->n = n;
    a->offsets = offsets;
    a->sets = (const VkDescriptorSet *)beside(now, &to, sets, n * sizeof *sets);
    a->offset = (const uint32_t *)beside(now, &to, offset, offsets * sizeof *offset);
    MAKE(BIND_SETS);
}

void recCmdPushConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages,
                         uint32_t at, uint32_t bytes, const void *values)
{
    ENTRY(Push, PUSH, ROUND(bytes));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->layout = layout;
    a->stages = stages;
    a->at = at;
    a->bytes = bytes;
    a->values = beside(now, &to, values, bytes);
    MAKE(PUSH);
}

void recCmdBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t n,
                             const VkBuffer *buffers, const VkDeviceSize *at)
{
    ENTRY(Vertices, BIND_VERTICES, ROUND(n * sizeof *buffers) + ROUND(n * sizeof *at));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->first = first;
    a->n = n;
    a->buffers = (const VkBuffer *)beside(now, &to, buffers, n * sizeof *buffers);
    a->at = (const VkDeviceSize *)beside(now, &to, at, n * sizeof *at);
    MAKE(BIND_VERTICES);
}

void recCmdBindIndexBuffer(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize at, VkIndexType type)
{
    ENTRY(Indices, BIND_INDICES, 0);

    a->cmd = cmd;
    a->buffer = buffer;
    a->at = at;
    a->type = type;
    MAKE(BIND_INDICES);
}

void recCmdDrawIndexed(VkCommandBuffer cmd, uint32_t indices, uint32_t instances, uint32_t first,
                       int32_t vertex, uint32_t instance)
{
    words(DRAW_INDEXED, cmd, indices, instances, first, (uint32_t)vertex, instance);
    if (++r.draws >= DRAWS)
        hand_over();
}

void recCall(VkCommandBuffer cmd, void (*make_it)(VkCommandBuffer cmd, const void *data),
             const void *data, size_t bytes)
{
    ENTRY(Call, CALL, ROUND(bytes));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->make = make_it;
    a->data = beside(now, &to, data, bytes);
    MAKE(CALL);
}

void recCmdDraw(VkCommandBuffer cmd, uint32_t vertices, uint32_t instances, uint32_t first,
                uint32_t instance)
{
    words(DRAW, cmd, vertices, instances, first, instance, 0);
}

static void rects(uint32_t op, VkCommandBuffer cmd, uint32_t first, uint32_t n, const void *values,
                  size_t each)
{
    ENTRY(Rects, op, ROUND(n * each));
    uint8_t *to = AFTER(a);

    a->cmd = cmd;
    a->first = first;
    a->n = n;
    a->values = beside(now, &to, values, n * each);
    MAKE(op);
}

void recCmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkViewport *v)
{
    rects(VIEWPORT, cmd, first, n, v, sizeof *v);
}

void recCmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t n, const VkRect2D *rect)
{
    rects(SCISSOR, cmd, first, n, rect, sizeof *rect);
}

void recCmdSetBlendConstants(VkCommandBuffer cmd, const float c[4])
{
    floats(BLEND_CONSTANTS, cmd, c[0], c[1], c[2], c[3]);
}

void recCmdSetLineWidth(VkCommandBuffer cmd, float width)
{
    floats(LINE_WIDTH, cmd, width, 0, 0, 0);
}

void recCmdSetDepthBias(VkCommandBuffer cmd, float constant, float clamp, float slope)
{
    floats(BIAS, cmd, constant, clamp, slope, 0);
}

void recCmdSetPrimitiveTopology(VkCommandBuffer cmd, VkPrimitiveTopology topology)
{
    words(TOPOLOGY, cmd, (uint32_t)topology, 0, 0, 0, 0);
}

void recCmdSetCullMode(VkCommandBuffer cmd, VkCullModeFlags mode)
{
    words(CULL, cmd, mode, 0, 0, 0, 0);
}

void recCmdSetFrontFace(VkCommandBuffer cmd, VkFrontFace face)
{
    words(FRONT, cmd, (uint32_t)face, 0, 0, 0, 0);
}

void recCmdSetDepthTestEnable(VkCommandBuffer cmd, VkBool32 on)
{
    words(DEPTH_TEST, cmd, on, 0, 0, 0, 0);
}

void recCmdSetDepthWriteEnable(VkCommandBuffer cmd, VkBool32 on)
{
    words(DEPTH_WRITE, cmd, on, 0, 0, 0, 0);
}

void recCmdSetDepthCompareOp(VkCommandBuffer cmd, VkCompareOp op)
{
    words(DEPTH_OP, cmd, (uint32_t)op, 0, 0, 0, 0);
}

void recCmdSetDepthBiasEnable(VkCommandBuffer cmd, VkBool32 on)
{
    words(BIAS_ON, cmd, on, 0, 0, 0, 0);
}

void recCmdSetStencilTestEnable(VkCommandBuffer cmd, VkBool32 on)
{
    words(STENCIL_TEST, cmd, on, 0, 0, 0, 0);
}

void recCmdSetStencilOp(VkCommandBuffer cmd, VkStencilFaceFlags faces, VkStencilOp fail,
                        VkStencilOp pass, VkStencilOp zfail, VkCompareOp op)
{
    words(STENCIL_OP, cmd, faces, (uint32_t)fail, (uint32_t)pass, (uint32_t)zfail, (uint32_t)op);
}

void recCmdSetStencilCompareMask(VkCommandBuffer cmd, VkStencilFaceFlags faces, uint32_t mask)
{
    words(STENCIL_COMPARE, cmd, faces, mask, 0, 0, 0);
}

void recCmdSetStencilWriteMask(VkCommandBuffer cmd, VkStencilFaceFlags faces, uint32_t mask)
{
    words(STENCIL_WRITE, cmd, faces, mask, 0, 0, 0);
}

void recCmdSetStencilReference(VkCommandBuffer cmd, VkStencilFaceFlags faces, uint32_t ref)
{
    words(STENCIL_REF, cmd, faces, ref, 0, 0, 0);
}

void recCmdSetColorBlend(VkCommandBuffer cmd, VkBool32 on, const VkColorBlendEquationEXT *e,
                         VkColorComponentFlags mask)
{
    ENTRY(Blend, COLOR_BLEND, 0);

    a->cmd = cmd;
    a->on = on;
    a->e = *e;
    a->mask = mask;
    MAKE(COLOR_BLEND);
}
