/*
 * The window's swap chain (nv2a_vk_present.h). The thread owns it and does its
 * own submissions: with vsync on a queue of its own where the card has a second
 * one, so the executor never waits for the display (on_own()).
 */
#if defined(_WIN32)
#include <windows.h>
#else
#include "platform/xbox_winnt.h"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "nv2a_vk_present.h"
#include "nv2a_vk_smooth.h"
#include "nv2a_vk_window_draw.h"
#include "nv2a_vk_settings.h"
#include "nv2a_capture.h"

Nv2aVkAspect nv2a_vk_present_aspect(Nv2aVkAspect asked, int wide)
{
    if (asked != NV2A_VK_ASPECT_AUTO)
        return asked;
    return wide ? NV2A_VK_ASPECT_16_9 : NV2A_VK_ASPECT_4_3;
}

void nv2a_vk_present_fit(uint32_t win_w, uint32_t win_h, Nv2aVkAspect aspect, uint32_t pic_w,
                         uint32_t h, uint32_t rows, unsigned crop, VkOffset3D to[2],
                         VkOffset3D from[2])
{
    uint32_t w = win_w, full = win_h, x = 4, y = 3, cx, cy, last;

    if (aspect == NV2A_VK_ASPECT_16_9) {
        x = 16;
        y = 9;
    }
    if ((uint64_t)win_w * y > (uint64_t)win_h * x)
        w = (uint32_t)(((uint64_t)win_h * x + y / 2) / y);
    else
        full = (uint32_t)(((uint64_t)win_w * y + x / 2) / x);
    if (crop > NV2A_VK_OVERSCAN_MAX)
        crop = NV2A_VK_OVERSCAN_MAX;
    /* The same share of the width and the height at each edge, so the shape stays. */
    cx = (uint32_t)(((uint64_t)pic_w * crop + 500) / 1000);
    cy = (uint32_t)(((uint64_t)rows * crop + 500) / 1000);
    last = h < rows - cy ? h : rows - cy;
    memset(to, 0, 2 * sizeof *to);
    memset(from, 0, 2 * sizeof *from);
    from[0].x = (int32_t)cx;
    from[0].y = (int32_t)cy;
    from[1].x = (int32_t)(pic_w - cx);
    from[1].y = (int32_t)(last > cy ? last : cy);
    from[1].z = 1;
    to[0].x = (int32_t)((win_w - w) / 2);
    to[0].y = (int32_t)((win_h - full) / 2);
    to[1].x = to[0].x + (int32_t)w;
    to[1].y = to[0].y + (int32_t)((uint64_t)full * (uint32_t)(from[1].y - from[0].y)
                                  / (rows - 2 * cy));
    to[1].z = 1;
}

void nv2a_vk_present_size(uint32_t *win_w, uint32_t *win_h, Nv2aVkAspect aspect, uint32_t pic_w,
                          uint32_t h, uint32_t rows, unsigned crop)
{
    const uint64_t w = *win_w, full = *win_h;
    VkOffset3D to[2], from[2];
    uint64_t n = 1, d = 2, a, b;        /* what is needed of the window: n / d */
    int i;

    nv2a_vk_present_fit(*win_w, *win_h, aspect, pic_w, h, rows, crop, to, from);
    for (i = 0; i < 2; i++) {
        a = (uint64_t)(i ? from[1].y - from[0].y : from[1].x - from[0].x);
        b = (uint64_t)(i ? to[1].y - to[0].y : to[1].x - to[0].x);
        if (b && a * d > n * b) {
            n = a;
            d = b;
        }
    }
    if (n < d) {
        *win_w = (uint32_t)((w * n + d - 1) / d);
        *win_h = (uint32_t)((full * n + d - 1) / d);
    }
}

int nv2a_vk_present_fill(uint32_t w, uint32_t h)
{
    uint32_t n = w / 640 + (w % 640 != 0), m = h / 480 + (h % 480 != 0);

    n = n > m ? n : m;
    return n < 1 ? 1 : n > NV2A_VK_SCALES ? NV2A_VK_SCALES : (int)n;
}

/* As asked for (nv2a_vk_settings.c reads their environment variables). */
static volatile int s_vsync = 1, s_filter, s_smooth;    /* fifo, linear, off */

static const char *const s_vsyncs[4] = { "mailbox", "fifo", "adaptive", "immediate" };

void nv2a_vk_present_vsync(int mode)
{
    if (mode >= 0 && mode < 4)
        s_vsync = mode;
}

int nv2a_vk_present_vsync_is(void) { return s_vsync; }

void nv2a_vk_present_filter(int filter) { s_filter = filter != 0; }

int nv2a_vk_present_filter_is(void) { return s_filter; }

static volatile int s_overscan;         /* per mille */

void nv2a_vk_present_overscan(unsigned per_mille)
{
    s_overscan = (int)(per_mille > NV2A_VK_OVERSCAN_MAX ? NV2A_VK_OVERSCAN_MAX : per_mille);
}

unsigned nv2a_vk_present_overscan_is(void) { return (unsigned)s_overscan; }

void nv2a_vk_present_smooth(int how)
{
    if (how >= 0 && how < NV2A_VK_SMOOTHS)
        s_smooth = how;
}

int nv2a_vk_present_smooth_is(void) { return s_smooth; }

#if defined(_WIN32) || defined(__ANDROID__)

#if defined(_WIN32)
#include <vulkan/vulkan_win32.h>
#define SURFACE_EXTENSION VK_KHR_WIN32_SURFACE_EXTENSION_NAME
#define CHAIN_WINDOW(F) F(vkCreateWin32SurfaceKHR)
#else
#include <android/native_window.h>
#include <vulkan/vulkan_android.h>
#define SURFACE_EXTENSION VK_KHR_ANDROID_SURFACE_EXTENSION_NAME
#define CHAIN_WINDOW(F) F(vkCreateAndroidSurfaceKHR)
#define _fseeki64 fseeko
#define __stat64 stat
#define _stat64 stat
#endif
#include "kernel.h"
#include "nv2a_perf.h"
#include "nv2a_late.h"
#include "platform/host_log.h"
#include "platform/host_time.h"
#include "platform/recomp_exit_hook.h"
#include "platform/win_dpi.h"
#include "../video/host_window.h"
#include "../nv2a/nv2a_mmio_hook.h"     /* the display palette */
#include "../video/settings_menu.h"
#include "nv2a_vk_present_spirv.h"
#if defined(XBOXRECOMP_IMGUI)
#include "../input/pad_hold.h"
#include "nv2a_vk_menu.h"
#include "nv2a_vk_panel.h"
#include "nv2a_vk_audio.h"
#endif

#define PICTURES 6
#define SLOTS    2              /* of the thread's, in flight */
#define IMAGES   64             /* of the swap chain, at most: the driver chooses, and
                                 * Android's queue of them has no more */
#define QUIET_MS 8u             /* looks for the video overlay's frames */
#define OVER_W   640u           /* what that is drawn over */
#define OVER_H   480u
#define PANEL_MS nv2a_vk_panel_ms()     /* the panel is drawn again, with no new picture */
#define MENU_MS  15u            /* and the menu */
#define STILL_MS 100u           /* the menu alone, after so long with no picture from the title */

#define CHAIN_INSTANCE(F) \
    CHAIN_WINDOW(F) F(vkDestroySurfaceKHR) F(vkGetPhysicalDeviceSurfaceSupportKHR) \
    F(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) F(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    F(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define CHAIN_DEVICE(F) \
    F(vkCreateSwapchainKHR) F(vkDestroySwapchainKHR) F(vkGetSwapchainImagesKHR) \
    F(vkAcquireNextImageKHR) F(vkQueuePresentKHR) F(vkQueueWaitIdle) \
    F(vkCmdClearColorImage) F(vkUnmapMemory) F(vkGetSemaphoreCounterValue)
#define DECLARE(name) static PFN_##name name;
CHAIN_INSTANCE(DECLARE)
CHAIN_DEVICE(DECLARE)

/* FREE: anyone's. TAKEN: the executor's. QUEUED: to be shown. HELD: the
 * thread's. SHOWN: in the window, kept to draw it again. RETIRED: done with
 * once the GPU is past its copy and what showed it. */
enum { FREE, TAKEN, QUEUED, HELD, SHOWN, RETIRED };

typedef struct {
    int      state;
    VkImage  image;
    VkDeviceMemory mem;
    VkFormat format;
    uint32_t w, h, rows, frame;
    uint64_t number, blit, order;       /* the last of each; blit 0: none */
    uint64_t queued;                    /* when, in ns */
} Picture;

/* Where the thread's time with a picture goes, for late(). */
enum { STEP_WAKE, STEP_WINDOW, STEP_FENCE, STEP_ACQUIRE, STEP_RECORD, STEP_LOCK, STEP_SUBMIT,
       STEP_PRESENT, STEPS };
static double s_step_ms[STEPS];
static uint64_t s_step_at;
#define LATE_MS      40.0       /* from handed over to presented: said, */
#define LATE_EACH_MS 250.0      /* so often at most */

static void step(int which)
{
    uint64_t now = xbox_HostNowNs();

    s_step_ms[which] = (double)(now - s_step_at) / 1e6;
    s_step_at = now;
}

static void late(uint32_t frame)
{
    static const char *const name[STEPS] = { "wake", "window", "fence", "acquire", "record",
                                             "lock", "submit", "present" };
    static uint64_t said;
    double all = 0.0;
    Nv2aVkStats st;
    char line[256];
    int i, n = 0;

    for (i = 0; i < STEPS; i++) {
        all += s_step_ms[i];
        n += snprintf(line + n, sizeof line - (size_t)n, "%s%s %.1f", i ? ", " : "", name[i],
                      s_step_ms[i]);
    }
    nv2a_vk_stats(&st);
    nv2a_late_window(frame, all, s_step_ms[STEP_FENCE] + s_step_ms[STEP_ACQUIRE],
                     st.specialized_due);
    if (all < LATE_MS || (double)(s_step_at - said) / 1e6 < LATE_EACH_MS)
        return;
    said = s_step_at;
    xbox_HostLog("[NV2A-VK] a picture took %.0f ms to the window: %s; %u to compile\n", all,
                 line, st.specialized_due);
}

typedef struct {
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired;
    VkQueryPool clock;          /* when the GPU began and ended, or none */
    int clocked;                /* and that is still to be read */
    uint32_t frame;             /* whose picture it was, 0: one shown again */
    /* The display palette's pass (palette_now). */
    VkDescriptorSet set;
    VkBuffer rgb_buffer;
    VkDeviceMemory rgb_mem;
    uint32_t *rgb;
    VkImageView from;           /* the picture it reads */
} Slot;

static struct {
    int opened;
    volatile LONG closed;       /* the window; the title goes on */
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    uint32_t family;
    VkQueue queue, draws_on;    /* the window's own and the rasteriser's; the same if shared */
    int shared;
    VkSemaphore timeline;
    VkPhysicalDeviceMemoryProperties mem;
    double tick_ms;             /* of the GPU's clock; 0: it has none */

#if defined(_WIN32)
    HWND window;
#else
    ANativeWindow *window;      /* the surface's, ours to release */
#endif
    VkSurfaceKHR surface;
    int lost;                   /* the surface is: surface_again() */
    VkSurfaceFormatKHR format;
    VkPresentModeKHR mode;
    int vsync;                  /* what the mode was chosen for */
    VkSwapchainKHR chain;
    VkExtent2D size;            /* of its images */
    VkExtent2D window_size;     /* and of what they are shown in: as large, or larger */
    uint32_t last_w, last_h, last_rows; /* of the newest picture */
    int whole;                  /* RECOMP_PRESENT_SIZE=window */
    int draws;                  /* pictures are drawn into it, not copied (nv2a_vk_window_draw.h) */
    VkImage image[IMAGES];
    VkImageView view[IMAGES];   /* for the panel */
    VkSemaphore done[IMAGES];   /* the picture is in that image */
    uint32_t images;
    int can_read;               /* its images, for watch */

    Slot slot[SLOTS];
    uint32_t next_slot;
    VkSemaphore blits;          /* the number of the last show() done */
    uint64_t blit;
    HANDLE ready, idle;

    /* A picture with the video overlay, put together by the CPU. */
    Picture over;
    VkBuffer over_buffer;
    VkDeviceMemory over_mem;
    uint32_t *over_px;
    Slot over_slot;
    int over_made;              /* -1: cannot be */

    /* The display palette (palette.comp), made once a title sets one. */
    int pal_made;               /* -1: cannot be */
    VkDescriptorSetLayout pal_set_layout;
    VkPipelineLayout pal_layout;
    VkPipeline pal_pipe;
    VkDescriptorPool pal_pool;
    Picture pal_out;            /* the picture through it, shown in its place */
    VkImageView pal_view;
} p;

static Picture s_pic[PICTURES];
static uint64_t s_order;
static SRWLOCK s_lock = SRWLOCK_INIT;           /* the pictures and the stats */
static SRWLOCK s_queue_lock = SRWLOCK_INIT;     /* p.queue */
static SRWLOCK s_draw_lock = SRWLOCK_INIT;      /* p.draws_on, if it is another. Taken second */
static Nv2aVkPresentStats s_stats;
static void (*volatile s_watch)(const uint32_t *, uint32_t, uint32_t);
static volatile unsigned s_watch_every;
static volatile LONG s_fill = 1;        /* nv2a_vk_present_scale() */

/* ---- what it needs ------------------------------------------------------- */

int nv2a_vk_present_possible(void) { return 1; }

int nv2a_vk_present_can(VkInstance instance, VkPhysicalDevice phys, uint32_t family)
{
#if defined(__ANDROID__)            /* every queue can: VK_KHR_android_surface */
    (void)instance; (void)phys; (void)family;
    return 1;
#else
    PFN_vkGetPhysicalDeviceWin32PresentationSupportKHR can =
        (PFN_vkGetPhysicalDeviceWin32PresentationSupportKHR)
            vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceWin32PresentationSupportKHR");

    return can && can(phys, family);
#endif
}

const char *const *nv2a_vk_present_instance_extensions(uint32_t *n)
{
    static const char *const list[] = { VK_KHR_SURFACE_EXTENSION_NAME,
                                        SURFACE_EXTENSION };
    *n = 2;
    return list;
}

const char *const *nv2a_vk_present_device_extensions(uint32_t *n)
{
    static const char *const list[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };

    *n = 1;
    return list;
}

void nv2a_vk_present_lock(int always)
{
    if (always || p.shared)
        AcquireSRWLockExclusive(&s_queue_lock);
    if (!p.shared)
        AcquireSRWLockExclusive(&s_draw_lock);
}

void nv2a_vk_present_unlock(int always)
{
    if (!p.shared)
        ReleaseSRWLockExclusive(&s_draw_lock);
    if (always || p.shared)
        ReleaseSRWLockExclusive(&s_queue_lock);
}

/* Nothing else shows the pictures: the process ends, as when its window is
 * closed (host_window.c). */
/* Whether the pictures go to the window on its own queue. Where a present waits for the display
 * they do, else it would hold the title. Otherwise they go behind the frames they are of: the
 * card takes turns between two queues, and up to a quarter of the pictures were overtaken by the
 * next before they were in the window (a Radeon). The title draws a little less for it, and up to
 * some 300 frames a second more of them are seen. */
static int on_own(void)
{
    return p.shared || p.mode == VK_PRESENT_MODE_FIFO_KHR || p.mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
}

/* Past the presents' waits too. */
static VkResult queues_idle(void)
{
    VkResult r, other = VK_SUCCESS;

    nv2a_vk_present_lock(1);
    r = vkQueueWaitIdle(p.queue);
    if (!p.shared)
        other = vkQueueWaitIdle(p.draws_on);
    nv2a_vk_present_unlock(1);
    return r != VK_SUCCESS ? r : other;
}

static void stop(const char *why)
{
    fprintf(stderr, "[NV2A-VK] cannot show the pictures: %s\n", why);
    recomp_exit_hook_run("vulkan window");
    xbox_HostLogFlush();
    fflush(stdout);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 1);
}

void nv2a_vk_present_watch(void (*fn)(const uint32_t *px, uint32_t w, uint32_t h),
                           unsigned every)
{
    s_watch_every = every ? every : 1;
    s_watch = fn;
}

static void write_bmp(const char *name, const uint32_t *px, uint32_t w, uint32_t h)
{
    uint32_t head[13] = { 0 };
    char part[MAX_PATH + 8];
    FILE *f;

    /* under another name until it is whole, so whoever waits for it never
     * reads half a file */
    snprintf(part, sizeof part, "%s.part", name);
    f = fopen(part, "wb");
    if (!f)
        return;
    head[0] = 54 + w * h * 4;
    head[2] = 54;
    head[3] = 40;
    head[4] = w;
    head[5] = (uint32_t)-(int32_t)h;
    head[6] = 1u | 32u << 16;
    fwrite("BM", 1, 2, f);
    fwrite(head, 4, 13, f);
    fwrite(px, 4, (size_t)w * h, f);
    if (fclose(f) == 0)
#if defined(_WIN32)
        MoveFileExA(part, name, MOVEFILE_REPLACE_EXISTING);
#else
        rename(part, name);
#endif
}

static void dump(const uint32_t *px, uint32_t w, uint32_t h)
{
    static unsigned n;
    char name[512];

    snprintf(name, sizeof name, "%s%04u.bmp", getenv("RECOMP_NV2A_VK_PRESENT_DUMP"), n++);
    write_bmp(name, px, w, h);
}

/* RECOMP_NV2A_VK_SHOT=<file>: each line appended to it is a path, and the next
 * picture the window gets is written there as a BMP (to every path asked for
 * since the last one). Read by the present thread only; nothing is read back
 * from the card until a line comes. The picture is the title's next one, or
 * the last one again once it has drawn none for SHOT_IDLE_MS; a thread of
 * its own waits for the copy and writes the files.
 * Limits: the file is only appended to, a line at a time, each under MAX_PATH
 * and 4 KB; a failed write is not noticed; each picture in flight holds a
 * thread and a buffer; shots in flight at exit are lost. */
#define SHOT_POLL_MS 25u
#define SHOT_IDLE_MS 100u
#define SHOT_MAX 16
static struct {
    const char *file;
    long long pos;              /* read up to */
    ULONGLONG polled;
    ULONGLONG since;            /* the first pending one came */
    char next[SHOT_MAX][MAX_PATH];
    int pending;                /* of next[] */
    int said;                  /* that the window cannot be read */
} s_shot;

static void shot_poll(void)
{
    char buf[4096], *line, *end;
    FILE *f;
    size_t n;

    if (!s_shot.file || GetTickCount64() - s_shot.polled < SHOT_POLL_MS)
        return;
    s_shot.polled = GetTickCount64();
    f = fopen(s_shot.file, "rb");
    if (!f)
        return;
    _fseeki64(f, s_shot.pos, SEEK_SET);
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    /* whole lines only; past SHOT_MAX pending, the last one is replaced */
    for (line = buf; (end = strchr(line, '\n')) != NULL; line = end + 1) {
        s_shot.pos += end + 1 - line;
        *end = 0;
        if (end > line && end[-1] == '\r')
            end[-1] = 0;
        if (*line) {
            int i = s_shot.pending < SHOT_MAX ? s_shot.pending++ : SHOT_MAX - 1;

            snprintf(s_shot.next[i], sizeof s_shot.next[i], "%s", line);
            if (i == 0)
                s_shot.since = s_shot.polled;
        }
    }
}

/* ---- the swap chain ------------------------------------------------------ */

static uint32_t memory_for(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;

    for (i = 0; i < p.mem.memoryTypeCount; i++)
        if ((bits >> i & 1u) && (p.mem.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

/* Every slot's work is past. */
static void slots_wait(void)
{
    uint32_t i;

    for (i = 0; i < SLOTS; i++)
        vkWaitForFences(p.dev, 1, &p.slot[i].fence, VK_TRUE, UINT64_MAX);
}

static void views_destroy(void)
{
    uint32_t i;

    for (i = 0; i < IMAGES; i++) {
        if (p.view[i])
            vkDestroyImageView(p.dev, p.view[i], NULL);
        p.view[i] = VK_NULL_HANDLE;
    }
}

/* What a call that failed so leaves: 0, a new surface is all it takes; else -1. */
static int failed(VkResult r)
{
    if (r != VK_ERROR_SURFACE_LOST_KHR)
        return -1;
    p.lost = 1;
    return 0;
}

static int surface_again(void);
static Nv2aVkAspect aspect_now(void);

/* The size to show in now, p.window_size or less; 0 when there is nothing to show in. */
static int window_size(VkSurfaceCapabilitiesKHR *c, VkExtent2D *size)
{
    int tries, ok;

    for (tries = 0;; tries++) {
        VkResult r;

#if defined(__ANDROID__)
        p.lost |= !xbox_AndroidWindowIs(p.window);
#endif
        if (p.lost && (ok = surface_again()) <= 0)
            return ok;
        r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(p.phys, p.surface, c);
        if (r == VK_SUCCESS)
            break;
        ok = failed(r);
        if (ok < 0 || tries)
            return ok;
    }
    *size = c->currentExtent;
    if (size->width == UINT32_MAX) {
#if defined(_WIN32)
        RECT r;

        GetClientRect(p.window, &r);
        size->width = (uint32_t)(r.right - r.left);
        size->height = (uint32_t)(r.bottom - r.top);
#else
        size->width = (uint32_t)ANativeWindow_getWidth(p.window);
        size->height = (uint32_t)ANativeWindow_getHeight(p.window);
#endif
    }
    p.window_size = *size;
#if defined(__ANDROID__)
    /* A tablet's GPU takes milliseconds to fill its screen: the system enlarges. Not a
     * picture in whole blocks, which has to be exact. */
    if (size->width && size->height && !p.whole && !s_filter)
        nv2a_vk_present_size(&size->width, &size->height, aspect_now(), p.last_w, p.last_h,
                             p.last_rows, nv2a_vk_present_overscan_is());
#endif
    return size->width && size->height;
}

/* Opaque, or as the window is (Android's windows may offer only that). 0: neither. */
static VkCompositeAlphaFlagBitsKHR alpha_of(const VkSurfaceCapabilitiesKHR *c)
{
    return c->supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
         ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
         : c->supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
         ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR : 0;
}

/* One of the window's size. 0: none now (minimised). -1: not at all. */
static int chain_make(void)
{
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkSurfaceCapabilitiesKHR c;
    VkSwapchainKHR old;
    VkExtent2D size;
    VkResult r;
    uint32_t i, n = IMAGES;
    int ok = window_size(&c, &size);

    if (ok <= 0)
        return ok;
    old = p.chain;                      /* none with a new surface */
    if (old) {
        slots_wait();
        queues_idle();
    }
    views_destroy();
    ci.surface = p.surface;
    ci.minImageCount = c.minImageCount < 3 ? 3 : c.minImageCount;
    if (c.maxImageCount && ci.minImageCount > c.maxImageCount)
        ci.minImageCount = c.maxImageCount;
    ci.imageFormat = p.format.format;
    ci.imageColorSpace = p.format.colorSpace;
    ci.imageExtent = size;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                  | (p.draws ? 0 : VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    p.can_read = (c.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (p.can_read)
        ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    /* A panel mounted sideways is the system's to turn, not ours. */
    ci.preTransform = c.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                    ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : c.currentTransform;
    ci.compositeAlpha = alpha_of(&c);
    ci.presentMode = p.mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    p.chain = VK_NULL_HANDLE;
    r = vkCreateSwapchainKHR(p.dev, &ci, NULL, &p.chain);
    if (old)
        vkDestroySwapchainKHR(p.dev, old, NULL);
    if (r != VK_SUCCESS) {
        p.chain = VK_NULL_HANDLE;
        return failed(r);
    }
    r = vkGetSwapchainImagesKHR(p.dev, p.chain, &n, p.image);
    if (r != VK_SUCCESS) {
        xbox_HostLog("[NV2A-VK] window: no images (%d)%s\n", (int)r,
                     r == VK_INCOMPLETE ? ", the driver has too many" : "");
        return -1;
    }
    p.images = n;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = p.format.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    for (i = 0; i < n; i++) {
        vi.image = p.image[i];
        if (vkCreateImageView(p.dev, &vi, NULL, &p.view[i]) != VK_SUCCESS
            || (!p.done[i] && vkCreateSemaphore(p.dev, &si, NULL, &p.done[i]) != VK_SUCCESS))
            return -1;
    }
    p.size = size;
    AcquireSRWLockExclusive(&s_lock);
    s_stats.chains++;
    ReleaseSRWLockExclusive(&s_lock);
    return 1;
}

/* ---- the thread ---------------------------------------------------------- */

static VkPipelineStageFlags2 stage_of(VkAccessFlags2 access)
{
    return access & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
         ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT
         : access & VK_ACCESS_2_SHADER_READ_BIT ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT   /* the menu */
         : access & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
         ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
}

static void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                    VkAccessFlags2 src, VkAccessFlags2 dst)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    b.srcStageMask = stage_of(src);
    b.dstStageMask = stage_of(dst);
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

#define DRAWN (VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT)

/* A pass over image i, in COLOR_ATTACHMENT_OPTIMAL. */
static void pass_begin(VkCommandBuffer cmd, uint32_t i, VkAttachmentLoadOp load)
{
    VkRenderingAttachmentInfo a = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };

    a.imageView = p.view[i];
    a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.loadOp = load;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.clearValue.color.float32[3] = 1.0f;
    ri.renderArea.extent = p.size;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &a;
    vkCmdBeginRendering(cmd, &ri);
}

#if defined(XBOXRECOMP_IMGUI)
#define MENU 0x100

/* the menu or a note: drawn again every MENU_MS */
static int panel_mode(void)
{
    return nv2a_vk_panel_mode()
         | (nv2a_vk_menu_open() || nv2a_vk_audio_notice() || nv2a_vk_compile_notice()
            || nv2a_vk_menu_hint() || nv2a_vk_capture_hint() ? MENU : 0);
}

/* How many rows a finger can hit (48 dp) the window is high; 0 on a desktop. */
static float finger_rows(void)
{
#if defined(__ANDROID__)
    float n = (float)p.window_size.height * 160.0f / (48.0f * (float)xbox_AndroidWindowDensity());

    return n < 10.0f ? 10.0f : n > 18.0f ? 18.0f : n;
#elif defined(_WIN32)
    static int gaming = -1;             /* SteamOS's gaming mode: a handheld, or a TV */

    if (gaming < 0) {
        const char *desktop = getenv("XDG_CURRENT_DESKTOP");

        gaming = getenv("GAMESCOPE_WAYLAND_DISPLAY") || (desktop && !strcmp(desktop, "gamescope"));
    }
    return gaming ? 13.0f : 0.0f;
#else
    return 0.0f;
#endif
}

/* In a pass. */
static void panel_draw(VkCommandBuffer cmd)
{
    Nv2aVkPanel panel;

    panel.instance = p.instance;
    panel.phys = p.phys;
    panel.dev = p.dev;
    panel.family = p.family;
    panel.queue = p.queue;
    panel.format = p.format.format;
    panel.in_flight = SLOTS;
#if defined(_WIN32)
    panel.scale = (float)xr_dpi_window(p.window) / 96.0f;
#else
    panel.scale = 1.0f;
#endif
    panel.rows = finger_rows();
    nv2a_vk_panel_draw(&panel, cmd, p.size.width, p.size.height);
}

static void panel_stop(void)
{
    queues_idle();
    nv2a_vk_panel_stop();
}
#else
#define MENU 0

static int panel_mode(void) { return 0; }
static unsigned nv2a_vk_panel_ms(void) { return 500u; }
static void panel_draw(VkCommandBuffer cmd) { (void)cmd; }
static void panel_stop(void) {}
#endif

/* What the window gets, for watch. */
typedef struct { VkBuffer buffer; VkDeviceMemory mem; void *map; } Read;

static int read_make(Read *r)
{
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;

    memset(r, 0, sizeof *r);
    ci.size = (VkDeviceSize)p.size.width * p.size.height * 4;
    ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(p.dev, &ci, NULL, &r->buffer) != VK_SUCCESS)
        return 0;
    vkGetBufferMemoryRequirements(p.dev, r->buffer, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_for(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex != UINT32_MAX
        && vkAllocateMemory(p.dev, &ai, NULL, &r->mem) == VK_SUCCESS) {
        vkBindBufferMemory(p.dev, r->buffer, r->mem, 0);
        if (vkMapMemory(p.dev, r->mem, 0, VK_WHOLE_SIZE, 0, &r->map) == VK_SUCCESS)
            return 1;
        vkFreeMemory(p.dev, r->mem, NULL);
    }
    vkDestroyBuffer(p.dev, r->buffer, NULL);
    r->buffer = VK_NULL_HANDLE;
    return 0;
}

/* A shot's read-back, done by a thread of its own: it waits for the copy
 * (p.blits reaching blit) and writes the files, so the present thread waits
 * for neither the card nor the disk. */
typedef struct {
    Read read;
    uint64_t blit;
    uint32_t w, h;
    int rgba, n;
    char path[SHOT_MAX][MAX_PATH];
} Shot;

static void read_free(Read *r)
{
    vkUnmapMemory(p.dev, r->mem);
    vkDestroyBuffer(p.dev, r->buffer, NULL);
    vkFreeMemory(p.dev, r->mem, NULL);
}

static void swizzle(uint32_t *px, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++)
        px[i] = (px[i] & 0xFF00FF00u) | (px[i] >> 16 & 0xFFu) | (px[i] & 0xFFu) << 16;
}

static DWORD WINAPI shot_thread(LPVOID arg)
{
    Shot *t = (Shot *)arg;
    VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
    int k;

    wi.semaphoreCount = 1;              /* until show() number blit is done */
    wi.pSemaphores = &p.blits;
    wi.pValues = &t->blit;
    vkWaitSemaphores(p.dev, &wi, UINT64_MAX);
    if (t->rgba)
        swizzle((uint32_t *)t->read.map, (size_t)t->w * t->h);
    for (k = 0; k < t->n; k++)
        write_bmp(t->path[k], (const uint32_t *)t->read.map, t->w, t->h);
    read_free(&t->read);
    free(t);
    return 0;
}

/* Hands r, with the copy queued for the pending shots, to a shot thread. */
static void shot_start(Read *r, int rgba)
{
    Shot *t = (Shot *)malloc(sizeof *t);

    t->read = *r;
    t->blit = p.blit;
    t->w = p.size.width;
    t->h = p.size.height;
    t->rgba = rgba;
    t->n = s_shot.pending;
    memcpy(t->path, s_shot.next, sizeof t->path);
    s_shot.pending = 0;
    CloseHandle(CreateThread(NULL, 0, shot_thread, t, 0, NULL));
}

/* For watch (1), on this thread; a shot (2) goes on to shot_start. */
static void read_done(Read *r, Slot *s, int want)
{
    uint32_t *px = (uint32_t *)r->map;
    int rgba = p.format.format == VK_FORMAT_R8G8B8A8_UNORM;

    if (!(want & 1)) {
        shot_start(r, rgba);
        return;
    }
    vkWaitForFences(p.dev, 1, &s->fence, VK_TRUE, UINT64_MAX);
    if (rgba)
        swizzle(px, (size_t)p.size.width * p.size.height);
    if (s_watch)
        s_watch(px, p.size.width, p.size.height);
    if (want & 2)
        shot_start(r, 0);               /* the copy is done and swizzled */
    else
        read_free(r);
}

/* ---- the video overlay ---------------------------------------------------- */

/* The GPU's time with a slot, for `frame`. */
static void clock_begin(Slot *s, uint32_t frame)
{
    if (!s->clock)
        return;
    s->frame = frame;
    s->clocked = 1;
    vkCmdResetQueryPool(s->cmd, s->clock, 0, 2);
    vkCmdWriteTimestamp2(s->cmd, VK_PIPELINE_STAGE_2_NONE, s->clock, 0);
}

static void clock_end(Slot *s)
{
    if (s->clock)
        vkCmdWriteTimestamp2(s->cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, s->clock, 1);
}

/* Once it is done. A picture shown again is no frame's, but what it took is not the next
 * one's either. */
static void clock_read(Slot *s)
{
    uint64_t t[2];

    if (!s->clocked || vkGetFenceStatus(p.dev, s->fence) != VK_SUCCESS)
        return;
    s->clocked = 0;
    if (vkGetQueryPoolResults(p.dev, s->clock, 0, 2, sizeof t, t, sizeof t[0],
                              VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        nv2a_perf_gpu_window(s->frame, (double)nv2a_perf_gpu_ticks(t, 1) * p.tick_ms);
}

static int picture_make(Picture *pic, VkFormat format, uint32_t w, uint32_t h);
static int image_make(Picture *pic, VkFormat format, uint32_t w, uint32_t h,
                      VkImageUsageFlags usage);
static int can_sample(VkFormat format);
static const char *slot_make(Slot *s);
static void choose_mode(void);

static void over_copy(VkBufferImageCopy *c)
{
    memset(c, 0, sizeof *c);
    c->imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c->imageSubresource.layerCount = 1;
    c->imageExtent.width = OVER_W;
    c->imageExtent.height = OVER_H;
    c->imageExtent.depth = 1;
}

static int over_make(void)
{
    const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                     | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkBufferCreateInfo ci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;

    if (p.over_made)
        return p.over_made > 0;
    p.over_made = -1;
    ci.size = OVER_W * OVER_H * 4;
    ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (slot_make(&p.over_slot)
        || !picture_make(&p.over, VK_FORMAT_B8G8R8A8_UNORM, OVER_W, OVER_H)
        || vkCreateBuffer(p.dev, &ci, NULL, &p.over_buffer) != VK_SUCCESS)
        return 0;
    p.over.rows = OVER_H;
    vkGetBufferMemoryRequirements(p.dev, p.over_buffer, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_for(req.memoryTypeBits, need
                                                      | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX)
        ai.memoryTypeIndex = memory_for(req.memoryTypeBits, need);
    if (ai.memoryTypeIndex == UINT32_MAX
        || vkAllocateMemory(p.dev, &ai, NULL, &p.over_mem) != VK_SUCCESS
        || vkBindBufferMemory(p.dev, p.over_buffer, p.over_mem, 0) != VK_SUCCESS
        || vkMapMemory(p.dev, p.over_mem, 0, VK_WHOLE_SIZE, 0, (void **)&p.over_px) != VK_SUCCESS)
        return 0;
    p.over_made = 1;
    return 1;
}

/* The picture, or black, with the overlay over it: in over_px, for p.over.
 * 0: not possible, and the overlay is not drawn. */
static int over_draw(const Picture *pic, uint32_t frame)
{
    static const VkClearColorValue black = { { 0, 0, 0, 1 } };
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkTimelineSemaphoreSubmitInfo ti = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkMemoryBarrier2 host = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo d = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkBufferImageCopy c;
    VkImageBlit b;
    Slot *s = &p.over_slot;
    VkResult r;

    if (!over_make()) {
        static uint32_t unseen[OVER_W * OVER_H];
        static int said;

        if (!said++)
            xbox_HostLog("[NV2A-VK] the video overlay is not shown: no memory\n");
        xbox_FramebufferOverlay(unseen);        /* the title waits for its frames */
        return 0;
    }
    vkResetCommandPool(p.dev, s->pool, 0);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s->cmd, &bi);
    clock_begin(s, frame);
    barrier(s->cmd, p.over.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_2_TRANSFER_READ_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdClearColorImage(s->cmd, p.over.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                         &all);
    if (pic) {
        barrier(s->cmd, p.over.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
        memset(&b, 0, sizeof b);
        b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
        nv2a_vk_present_fit(OVER_W, OVER_H, NV2A_VK_ASPECT_4_3, pic->w, pic->h, pic->rows, 0,
                            b.dstOffsets, b.srcOffsets);
        /* Nearest: the colour key is looked for. */
        vkCmdBlitImage(s->cmd, pic->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.over.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    }
    barrier(s->cmd, p.over.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
    over_copy(&c);
    vkCmdCopyImageToBuffer(s->cmd, p.over.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           p.over_buffer, 1, &c);
    host.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    host.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    d.memoryBarrierCount = 1;
    d.pMemoryBarriers = &host;
    vkCmdPipelineBarrier2(s->cmd, &d);
    clock_end(s);
    vkEndCommandBuffer(s->cmd);
    if (pic) {
        ti.waitSemaphoreValueCount = 1;
        ti.pWaitSemaphoreValues = &pic->number;
        si.pNext = &ti;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &p.timeline;
        si.pWaitDstStageMask = &stage;
    }
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s->cmd;
    /* The fence is past what was submitted before it too, which may still copy
     * from the buffer. */
    vkResetFences(p.dev, 1, &s->fence);
    nv2a_vk_present_lock(1);
    r = vkQueueSubmit(p.queue, 1, &si, s->fence);
    nv2a_vk_present_unlock(1);
    if (r != VK_SUCCESS || vkWaitForFences(p.dev, 1, &s->fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
        return 0;                       /* lost: the next submission says so */
    clock_read(s);
    xbox_FramebufferOverlay(p.over_px);
    return 1;
}

static Nv2aVkAspect aspect_now(void)
{
    return nv2a_vk_present_aspect(nv2a_vk_aspect_is(), xbox_DisplayIsWide());
}

int nv2a_vk_present_scale(void) { return p.opened && !p.closed ? (int)s_fill : 1; }

static void note_fill(void)
{
    VkOffset3D to[2], from[2];

    /* The whole picture's size, of which the crop leaves out a part. */
    nv2a_vk_present_fit(p.window_size.width, p.window_size.height, aspect_now(), 640, 480, 480,
                        nv2a_vk_present_overscan_is(), to, from);
    InterlockedExchange(&s_fill, nv2a_vk_present_fill(
        (uint32_t)((int64_t)(to[1].x - to[0].x) * 640 / (from[1].x - from[0].x)),
        (uint32_t)((int64_t)(to[1].y - to[0].y) * 480 / (from[1].y - from[0].y))));
}

/* ---- the display palette ------------------------------------------------- */

/* The pass's pipeline, once. 0: it cannot be, and pictures go out as drawn. */
static int palette_make(void)
{
    VkQueueFamilyProperties fam[16];
    VkDescriptorSetLayoutBinding b[3];
    VkDescriptorPoolSize sizes[3];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    VkShaderModule module = VK_NULL_HANDLE;
    uint32_t i, n = 16;
    VkResult r;

    if (p.pal_made)
        return p.pal_made > 0;
    p.pal_made = -1;
    vkGetPhysicalDeviceQueueFamilyProperties(p.phys, &n, fam);
    if (p.family >= n || !(fam[p.family].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        xbox_HostLog("[NV2A-VK] the display palette is not applied: no compute on the queue\n");
        return 0;
    }
    memset(b, 0, sizeof b);
    for (i = 0; i < 3; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    b[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    for (i = 0; i < 3; i++) {
        sizes[i].type = b[i].descriptorType;
        sizes[i].descriptorCount = SLOTS;
    }
    li.bindingCount = 3;
    li.pBindings = b;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &p.pal_set_layout;
    mi.codeSize = sizeof nv2a_vk_palette_comp_spv;
    mi.pCode = nv2a_vk_palette_comp_spv;
    dpi.maxSets = SLOTS;
    dpi.poolSizeCount = 3;
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorSetLayout(p.dev, &li, NULL, &p.pal_set_layout) != VK_SUCCESS
        || vkCreatePipelineLayout(p.dev, &pli, NULL, &p.pal_layout) != VK_SUCCESS
        || vkCreateDescriptorPool(p.dev, &dpi, NULL, &p.pal_pool) != VK_SUCCESS
        || vkCreateShaderModule(p.dev, &mi, NULL, &module) != VK_SUCCESS) {
        xbox_HostLog("[NV2A-VK] the display palette is not applied: no pipeline\n");
        return 0;
    }
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = p.pal_layout;
    r = vkCreateComputePipelines(p.dev, VK_NULL_HANDLE, 1, &ci, NULL, &p.pal_pipe);
    vkDestroyShaderModule(p.dev, module, NULL);
    if (r != VK_SUCCESS) {
        xbox_HostLog("[NV2A-VK] the display palette is not applied: no pipeline\n");
        return 0;
    }
    p.pal_made = 1;
    return 1;
}

/* The slot's descriptor set and palette buffer, once. */
static int palette_slot(Slot *s)
{
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;

    if (s->rgb)
        return 1;
    ai.descriptorPool = p.pal_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &p.pal_set_layout;
    bi.size = 256 * 4;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (vkAllocateDescriptorSets(p.dev, &ai, &s->set) == VK_SUCCESS
        && vkCreateBuffer(p.dev, &bi, NULL, &s->rgb_buffer) == VK_SUCCESS) {
        vkGetBufferMemoryRequirements(p.dev, s->rgb_buffer, &req);
        mi.allocationSize = req.size;
        mi.memoryTypeIndex = memory_for(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                          | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mi.memoryTypeIndex != UINT32_MAX
            && vkAllocateMemory(p.dev, &mi, NULL, &s->rgb_mem) == VK_SUCCESS
            && vkBindBufferMemory(p.dev, s->rgb_buffer, s->rgb_mem, 0) == VK_SUCCESS
            && vkMapMemory(p.dev, s->rgb_mem, 0, VK_WHOLE_SIZE, 0, (void **)&s->rgb) == VK_SUCCESS)
            return 1;
    }
    s->rgb = NULL;
    p.pal_made = -1;
    xbox_HostLog("[NV2A-VK] the display palette is not applied: no memory\n");
    return 0;
}

/* What the pass writes, the picture's size. */
static int palette_target(uint32_t w, uint32_t h)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };

    if (p.pal_view && p.pal_out.w == w && p.pal_out.h == h)
        return 1;
    slots_wait();                       /* the old one may still be read */
    if (p.pal_view)
        vkDestroyImageView(p.dev, p.pal_view, NULL);
    p.pal_view = VK_NULL_HANDLE;
    if (!image_make(&p.pal_out, VK_FORMAT_R8G8B8A8_UNORM, w, h,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                    | VK_IMAGE_USAGE_SAMPLED_BIT))
        return 0;
    vi.image = p.pal_out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(p.dev, &vi, NULL, &p.pal_view) != VK_SUCCESS) {
        p.pal_view = VK_NULL_HANDLE;
        return 0;
    }
    return 1;
}

/* The display palette, when a title has set one that changes anything. */
static int palette_is(uint8_t rgb[256 * 3])
{
    int i;

    if (!nv2a_hook_palette_snapshot(rgb))
        return 0;
    for (i = 0; i < 256 * 3 && rgb[i] == i / 3; i++)
        ;
    return i < 256 * 3;
}

static void palette_said(void)
{
    static int said;

    if (!said++)
        xbox_HostLog("[NV2A-VK] the title set a display palette: applied\n");
}

/* The display palette into the slot, for this picture. 0: the picture goes out
 * as drawn. After the slot's fence. */
static int palette_now(Slot *s, const Picture *pic)
{
    uint8_t rgb[256 * 3];
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkDescriptorImageInfo in = {0}, out = {0};
    VkDescriptorBufferInfo buf = {0};
    VkWriteDescriptorSet w[3];
    uint32_t i;

    if (s->from)
        vkDestroyImageView(p.dev, s->from, NULL);
    s->from = VK_NULL_HANDLE;
    if (p.pal_made < 0 || !palette_is(rgb) || !can_sample(pic->format) || !palette_make()
        || !palette_slot(s) || !palette_target(pic->w, pic->h))
        return 0;
    for (i = 0; i < 256; i++)
        s->rgb[i] = rgb[i * 3] | (uint32_t)rgb[i * 3 + 1] << 8 | (uint32_t)rgb[i * 3 + 2] << 16;
    vi.image = pic->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = pic->format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(p.dev, &vi, NULL, &s->from) != VK_SUCCESS) {
        s->from = VK_NULL_HANDLE;
        return 0;
    }
    in.imageView = s->from;
    in.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    out.imageView = p.pal_view;
    out.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    buf.buffer = s->rgb_buffer;
    buf.range = VK_WHOLE_SIZE;
    memset(w, 0, sizeof w);
    for (i = 0; i < 3; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = s->set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
    }
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w[0].pImageInfo = &in;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[1].pImageInfo = &out;
    w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w[2].pBufferInfo = &buf;
    vkUpdateDescriptorSets(p.dev, 3, w, 0, NULL);
    palette_said();
    return 1;
}

/* The picture through the palette into p.pal_out, left for the blit; the
 * picture is left as it was found. */
static void palette_record(Slot *s, const Picture *pic)
{
    const VkAccessFlags2 rd = VK_ACCESS_2_TRANSFER_READ_BIT;
    const VkAccessFlags2 sampled = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    const VkAccessFlags2 stored = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;

    barrier(s->cmd, pic->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, rd, sampled);
    barrier(s->cmd, p.pal_out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, rd,
            stored);
    vkCmdBindPipeline(s->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pal_pipe);
    vkCmdBindDescriptorSets(s->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.pal_layout, 0, 1, &s->set,
                            0, NULL);
    vkCmdDispatch(s->cmd, (pic->w + 7) / 8, (pic->h + 7) / 8, 1);
    barrier(s->cmd, pic->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sampled, rd);
    barrier(s->cmd, p.pal_out.image, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stored, rd);
}

/* For this picture, or what the palette makes of it; not for the video overlay,
 * which has no edges of the title's. After palette_now(). */
static int smooth_now(Slot *s, const Picture *pic, int pal)
{
    const Picture *from = pal ? &p.pal_out : pic;

    return nv2a_vk_smooth_prepare((unsigned)(s - p.slot), pic == &p.over ? NV2A_VK_SMOOTH_OFF
                                  : nv2a_vk_present_smooth_is(), from->image, from->format,
                                  pic->w, pic->h, slots_wait);
}

/* ---- the settings menu (src/video/settings_menu.h) ------------------------ */

static struct {
    int made;                           /* the pipeline; -1: cannot be */
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    Picture pic;                        /* its image and what is written into it */
    VkImageView view;
    VkBuffer buffer;
    VkDeviceMemory mem;
    uint32_t *px;
    int fresh;                          /* the buffer is ahead of the image */
    int on, x, y;                       /* as last asked for */
    unsigned number;
} s_menu;

static int menu_make(void)
{
    VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                       VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 };
    VkPushConstantRange push = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 2 * sizeof(int32_t) };
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState over = {0};
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    static const VkDynamicState dynamic[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
    int ok;

    if (s_menu.made)
        return s_menu.made > 0;
    s_menu.made = -1;
    li.bindingCount = 1;
    li.pBindings = &b;
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &s_menu.set_layout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &push;
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &size;
    ok = vkCreateDescriptorSetLayout(p.dev, &li, NULL, &s_menu.set_layout) == VK_SUCCESS
      && vkCreatePipelineLayout(p.dev, &pli, NULL, &s_menu.layout) == VK_SUCCESS
      && vkCreateDescriptorPool(p.dev, &dpi, NULL, &s_menu.pool) == VK_SUCCESS;
    ai.descriptorPool = s_menu.pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s_menu.set_layout;
    mi.codeSize = sizeof nv2a_vk_whole_vert_spv;
    mi.pCode = nv2a_vk_whole_vert_spv;
    ok = ok && vkAllocateDescriptorSets(p.dev, &ai, &s_menu.set) == VK_SUCCESS
      && vkCreateShaderModule(p.dev, &mi, NULL, &vert) == VK_SUCCESS;
    mi.codeSize = sizeof nv2a_vk_menu_frag_spv;
    mi.pCode = nv2a_vk_menu_frag_spv;
    ok = ok && vkCreateShaderModule(p.dev, &mi, NULL, &frag) == VK_SUCCESS;
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[0].module = vert;
    st[1].module = frag;
    st[0].pName = st[1].pName = "main";
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    over.blendEnable = VK_TRUE;
    over.srcColorBlendFactor = over.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    over.dstColorBlendFactor = over.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    over.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
                        | VK_COLOR_COMPONENT_A_BIT;
    cb.attachmentCount = 1;
    cb.pAttachments = &over;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dynamic;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &p.format.format;
    ci.pNext = &ri;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = s_menu.layout;
    ok = ok && vkCreateGraphicsPipelines(p.dev, VK_NULL_HANDLE, 1, &ci, NULL, &s_menu.pipe) == VK_SUCCESS;
    if (vert)
        vkDestroyShaderModule(p.dev, vert, NULL);
    if (frag)
        vkDestroyShaderModule(p.dev, frag, NULL);
    if (!ok) {
        fprintf(stderr, "[NV2A-VK] the settings menu is not shown: no pipeline\n");
        return 0;
    }
    s_menu.made = 1;
    return 1;
}

static void menu_release(void)
{
    if (!s_menu.pic.image && !s_menu.buffer)
        return;
    slots_wait();
    if (s_menu.view)
        vkDestroyImageView(p.dev, s_menu.view, NULL);
    if (s_menu.pic.image) {
        vkDestroyImage(p.dev, s_menu.pic.image, NULL);
        vkFreeMemory(p.dev, s_menu.pic.mem, NULL);
    }
    if (s_menu.buffer)
        vkDestroyBuffer(p.dev, s_menu.buffer, NULL);
    if (s_menu.mem)
        vkFreeMemory(p.dev, s_menu.mem, NULL);      /* unmaps it too */
    memset(&s_menu.pic, 0, sizeof s_menu.pic);
    s_menu.view = VK_NULL_HANDLE;
    s_menu.buffer = VK_NULL_HANDLE;
    s_menu.mem = VK_NULL_HANDLE;
    s_menu.px = NULL;
}

/* An image and a buffer of this size, none there. */
static int menu_image(uint32_t w, uint32_t h)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;
    VkDescriptorImageInfo in = {0};
    VkWriteDescriptorSet to = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };

    if (!image_make(&s_menu.pic, VK_FORMAT_B8G8R8A8_UNORM, w, h,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return 0;
    vi.image = s_menu.pic.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_B8G8R8A8_UNORM;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = vi.subresourceRange.layerCount = 1;
    bi.size = (VkDeviceSize)w * h * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateImageView(p.dev, &vi, NULL, &s_menu.view) != VK_SUCCESS
        || vkCreateBuffer(p.dev, &bi, NULL, &s_menu.buffer) != VK_SUCCESS)
        return 0;
    vkGetBufferMemoryRequirements(p.dev, s_menu.buffer, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_for(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                      | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX
        || vkAllocateMemory(p.dev, &ai, NULL, &s_menu.mem) != VK_SUCCESS
        || vkBindBufferMemory(p.dev, s_menu.buffer, s_menu.mem, 0) != VK_SUCCESS
        || vkMapMemory(p.dev, s_menu.mem, 0, VK_WHOLE_SIZE, 0, (void **)&s_menu.px) != VK_SUCCESS)
        return 0;
    in.imageView = s_menu.view;
    in.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    to.dstSet = s_menu.set;
    to.descriptorCount = 1;
    to.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    to.pImageInfo = &in;
    vkUpdateDescriptorSets(p.dev, 1, &to, 0, NULL);
    return 1;
}

/* Another menu than the window shows, or none any more. */
static int menu_another(void)
{
    SettingsMenuPicture m;
    int on = p.chain && settings_menu_picture((int)p.size.width, (int)p.size.height, &m);

    return on != s_menu.on || (on && (m.number != s_menu.number || m.x != s_menu.x || m.y != s_menu.y));
}

/* The menu for the window's size, ready for menu_record(); 0: none. After the
 * slot's fence, before it is reset. */
static int menu_now(void)
{
    SettingsMenuPicture m;

    s_menu.on = settings_menu_picture((int)p.size.width, (int)p.size.height, &m);
    if (!s_menu.on) {
        menu_release();
        return 0;
    }
    s_menu.x = m.x;
    s_menu.y = m.y;
    if (!m.pixels || m.width <= 0 || m.height <= 0 || !menu_make()) {
        s_menu.number = m.number;
        return 0;
    }
    if (!s_menu.px || s_menu.pic.w != (uint32_t)m.width || s_menu.pic.h != (uint32_t)m.height) {
        menu_release();
        if (!menu_image((uint32_t)m.width, (uint32_t)m.height)) {
            menu_release();
            s_menu.number = m.number;
            return 0;
        }
        s_menu.number = m.number - 1;
    }
    if (s_menu.number != m.number) {
        slots_wait();                   /* the buffer may still be read */
        memcpy(s_menu.px, m.pixels, (size_t)m.width * m.height * 4);
        s_menu.number = m.number;
        s_menu.fresh = 1;
    }
    return 1;
}

/* Over the window's image, left in COLOR_ATTACHMENT_OPTIMAL. */
static void menu_record(VkCommandBuffer cmd, uint32_t i, VkImageLayout now, VkAccessFlags2 wrote)
{
    VkViewport vp = { 0, 0, (float)p.size.width, (float)p.size.height, 0.0f, 1.0f };
    const int32_t at[2] = { s_menu.x, s_menu.y };
    const int32_t x0 = s_menu.x > 0 ? s_menu.x : 0, y0 = s_menu.y > 0 ? s_menu.y : 0;
    const int32_t x1 = min(s_menu.x + (int32_t)s_menu.pic.w, (int32_t)p.size.width);
    const int32_t y1 = min(s_menu.y + (int32_t)s_menu.pic.h, (int32_t)p.size.height);
    VkRect2D part;

    if (s_menu.fresh) {
        VkBufferImageCopy c = {0};

        barrier(cmd, s_menu.pic.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_2_SHADER_READ_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = s_menu.pic.w;
        c.imageExtent.height = s_menu.pic.h;
        c.imageExtent.depth = 1;
        vkCmdCopyBufferToImage(cmd, s_menu.buffer, s_menu.pic.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(cmd, s_menu.pic.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_ACCESS_2_SHADER_READ_BIT);
        s_menu.fresh = 0;
    }
    barrier(cmd, p.image[i], now, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, wrote, DRAWN);
    part.offset.x = x0;
    part.offset.y = y0;
    part.extent.width = x1 > x0 ? (uint32_t)(x1 - x0) : 0;
    part.extent.height = y1 > y0 ? (uint32_t)(y1 - y0) : 0;
    pass_begin(cmd, i, VK_ATTACHMENT_LOAD_OP_LOAD);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_menu.pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_menu.layout, 0, 1, &s_menu.set, 0, NULL);
    vkCmdPushConstants(cmd, s_menu.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof at, at);
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &part);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
}

/* The picture, or `from`, what the smoothing made of it, into the image by a clear and a
 * blit, with the panel over it. */
static void blit_record(Slot *s, const Picture *pic, VkImage from, uint32_t image, int panel)
{
    const VkImageLayout now = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkAccessFlags2 wrote = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkImage to = p.image[image];
    static const VkClearColorValue black = { { 0, 0, 0, 1 } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageBlit b;

    barrier(s->cmd, to, VK_IMAGE_LAYOUT_UNDEFINED, now, 0, wrote);
    vkCmdClearColorImage(s->cmd, to, now, &black, 1, &all);
    barrier(s->cmd, to, now, now, wrote, wrote);
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    nv2a_vk_present_fit(p.size.width, p.size.height, aspect_now(), pic->w, pic->h, pic->rows,
                        nv2a_vk_present_overscan_is(), b.dstOffsets, b.srcOffsets);
    if (b.dstOffsets[1].x > b.dstOffsets[0].x && b.dstOffsets[1].y > b.dstOffsets[0].y)
        vkCmdBlitImage(s->cmd, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, now, 1, &b,
                       nv2a_vk_present_filter_is() ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    if (panel) {
        barrier(s->cmd, to, now, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, wrote, DRAWN);
        pass_begin(s->cmd, image, VK_ATTACHMENT_LOAD_OP_LOAD);
        panel_draw(s->cmd);
        vkCmdEndRendering(s->cmd);
    }
}

/* The same in one pass, through the display palette too. */
static void draw_record(Slot *s, const Picture *pic, VkImage from, uint32_t image, int panel)
{
    const unsigned slot = (unsigned)(s - p.slot);
    uint8_t rgb[256 * 3];
    VkOffset3D at[2], part[2];
    int pal = palette_is(rgb), ok;

    if (pal)
        palette_said();
    ok = nv2a_vk_window_draw_prepare(slot, s->cmd, from,
                                     from == pic->image ? pic->format : NV2A_VK_SMOOTH_FORMAT,
                                     pal ? rgb : NULL, p.format.format);
    /* From DRAWN: the stage show() waits for the image in. */
    barrier(s->cmd, p.image[image], VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, DRAWN, DRAWN);
    pass_begin(s->cmd, image, VK_ATTACHMENT_LOAD_OP_CLEAR);
    if (ok) {
        nv2a_vk_present_fit(p.size.width, p.size.height, aspect_now(), pic->w, pic->h, pic->rows,
                            nv2a_vk_present_overscan_is(), at, part);
        nv2a_vk_window_draw(slot, s->cmd, at, part, pic->w, pic->h, nv2a_vk_present_filter_is());
    }
    if (panel)
        panel_draw(s->cmd);
    vkCmdEndRendering(s->cmd);
    if (ok)
        nv2a_vk_window_draw_done(slot, s->cmd);
}

static void record(Slot *s, const Picture *pic, uint32_t frame, uint32_t image, int panel,
                   Read *read, int pal, int smooth, int menu)
{
    const int drawn = p.draws || panel;
    VkImage to = p.image[image];
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkImageLayout now = drawn ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                              : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkAccessFlags2 wrote = drawn ? DRAWN : VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkImage from = pal ? p.pal_out.image : pic->image;

    vkResetCommandPool(p.dev, s->pool, 0);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s->cmd, &bi);
    clock_begin(s, frame);
    if (pic == &p.over) {
        VkBufferImageCopy c;

        barrier(s->cmd, pic->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_2_TRANSFER_READ_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        over_copy(&c);
        vkCmdCopyBufferToImage(s->cmd, p.over_buffer, pic->image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        barrier(s->cmd, pic->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
    }
    if (pal)
        palette_record(s, pic);
    if (smooth)
        from = nv2a_vk_smooth_record((unsigned)(s - p.slot), s->cmd);
    if (p.draws)
        draw_record(s, pic, from, image, panel);
    else
        blit_record(s, pic, from, image, panel);
    if (menu) {
        menu_record(s->cmd, image, now, wrote);
        now = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        wrote = DRAWN;
    }
    if (read) {
        VkBufferImageCopy c = {0};

        barrier(s->cmd, to, now, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, wrote,
                VK_ACCESS_2_TRANSFER_READ_BIT);
        now = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        wrote = 0;
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = p.size.width;
        c.imageExtent.height = p.size.height;
        c.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(s->cmd, to, now, read->buffer, 1, &c);
    }
    barrier(s->cmd, to, now, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, wrote, 0);
    clock_end(s);
    vkEndCommandBuffer(s->cmd);
}

/* Puts a picture in the window, with the panel or not and the video overlay or
 * not; with that, it may be none. watched: read it back for watch (1), a shot
 * (2). `frame`: whose picture it is, 0 for one shown before. 0: not now. -1: never
 * again. */
static int show(Picture *pic, uint32_t frame, int panel, int overlay, int watched)
{
    VkQueue queue;
    SRWLOCK *lock;
    Slot *s = &p.slot[p.next_slot];
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkTimelineSemaphoreSubmitInfo ti = { VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    VkSemaphore waits[2], signals[2];
    VkPipelineStageFlags stages[2] = { VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT };
    uint64_t numbers[2] = { 0, pic ? pic->number : 0 }, after[2] = { 0, p.blit + 1 };
    uint32_t i = 0, tries;
    VkResult r;
    const Picture *from = pic;
    Read read;
    int reading, pal, smooth, menu;

    step(STEP_WINDOW);
    vkWaitForFences(p.dev, 1, &s->fence, VK_TRUE, UINT64_MAX);
    for (i = 0; i < SLOTS; i++)
        clock_read(&p.slot[i]);
    i = 0;
    step(STEP_FENCE);
    if (overlay && over_draw(pic, frame))
        from = &p.over;
    if (!from)
        return 0;
    for (tries = 0;; tries++) {
        if (!p.chain || tries) {
            int made = tries < 3 ? chain_make() : 0;

            if (made <= 0)
                return made;
        }
        r = vkAcquireNextImageKHR(p.dev, p.chain, 1000000000ull, s->acquired, VK_NULL_HANDLE, &i);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
            break;
        if (r == VK_TIMEOUT || r == VK_NOT_READY)
            return 0;
        if (r != VK_ERROR_OUT_OF_DATE_KHR && failed(r) < 0)
            return -1;
    }
    step(STEP_ACQUIRE);
    note_fill();
    reading = watched && p.can_read && read_make(&read);
    pal = !p.draws && palette_now(s, from);     /* else in the draw */
    smooth = smooth_now(s, from, pal);
    if (pal || smooth)                  /* a pass reads the picture */
        stages[1] |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (p.draws) {
        stages[0] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        stages[1] |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    menu = menu_now();
    vkResetFences(p.dev, 1, &s->fence);
    record(s, from, frame, i, panel, reading ? &read : NULL, pal, smooth, menu);
    waits[0] = s->acquired;
    waits[1] = p.timeline;
    ti.waitSemaphoreValueCount = 2;
    ti.pWaitSemaphoreValues = numbers;
    ti.signalSemaphoreValueCount = 2;
    ti.pSignalSemaphoreValues = after;
    si.pNext = &ti;
    si.waitSemaphoreCount = 2;
    si.pWaitSemaphores = waits;
    si.pWaitDstStageMask = stages;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s->cmd;
    signals[0] = p.done[i];
    signals[1] = p.blits;
    si.signalSemaphoreCount = 2;
    si.pSignalSemaphores = signals;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &p.done[i];
    pi.swapchainCount = 1;
    pi.pSwapchains = &p.chain;
    pi.pImageIndices = &i;
    step(STEP_RECORD);
    queue = on_own() ? p.queue : p.draws_on;
    lock = queue == p.queue ? &s_queue_lock : &s_draw_lock;
    AcquireSRWLockExclusive(lock);
    step(STEP_LOCK);
    r = vkQueueSubmit(queue, 1, &si, s->fence);
    step(STEP_SUBMIT);
    if (r == VK_SUCCESS)
        r = vkQueuePresentKHR(queue, &pi);
    ReleaseSRWLockExclusive(lock);
    step(STEP_PRESENT);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_OUT_OF_DATE_KHR
        && failed(r) < 0)
        return -1;
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)
        nv2a_perf_sent();
    ++p.blit;
    if (pic)
        pic->blit = p.blit;
    if (reading)
        read_done(&read, s, watched);
    p.next_slot = (p.next_slot + 1) % SLOTS;
    return 1;
}

/* Those the GPU is done with are free. With the lock. */
static void collect(void)
{
    uint64_t copies = 0, blits = 0;
    uint32_t i;

    if (!p.opened || vkGetSemaphoreCounterValue(p.dev, p.timeline, &copies) != VK_SUCCESS
        || vkGetSemaphoreCounterValue(p.dev, p.blits, &blits) != VK_SUCCESS)
        return;
    for (i = 0; i < PICTURES; i++)
        if (s_pic[i].state == RETIRED && s_pic[i].number <= copies && s_pic[i].blit <= blits)
            s_pic[i].state = FREE;
}

static Picture *oldest(void)
{
    Picture *best = NULL;
    uint32_t i;

    for (i = 0; i < PICTURES; i++)
        if (s_pic[i].state == QUEUED && (!best || s_pic[i].order < best->order))
            best = &s_pic[i];
    return best;
}

/* The next to show; those a later one has overtaken are passed over. It has once the card is done
 * with it: the title is a frame or two ahead of the card, and where the card is what takes long
 * the newest handed over would mean that every second picture is never seen, and no sooner. */
static Picture *next_picture(void)
{
    Picture *pic, *later;
    uint64_t done = 0;

    AcquireSRWLockExclusive(&s_lock);
    pic = oldest();
    if (pic)
        pic->state = HELD;
    ReleaseSRWLockExclusive(&s_lock);
    if (!pic)
        return NULL;
    if (!p.opened || vkGetSemaphoreCounterValue(p.dev, p.timeline, &done) != VK_SUCCESS)
        done = UINT64_MAX;
    for (;;) {
        AcquireSRWLockExclusive(&s_lock);
        later = oldest();
        if (!later || later->number > done)
            break;
        later->state = HELD;
        later->queued = pic->queued;    /* a late thread is seen, not only its last picture */
        pic->state = RETIRED;
        s_stats.passed_over++;
        ReleaseSRWLockExclusive(&s_lock);
        pic = later;
    }
    ReleaseSRWLockExclusive(&s_lock);
    return pic;
}

/* What the player got of the title's frames, every ten seconds: a counter in the title's
 * counts those that were passed over too. */
static void say_shown(ULONGLONG now)
{
    static ULONGLONG since;
    static Nv2aVkPresentStats was;
    Nv2aVkPresentStats is;

    if (since && now - since < 10000)
        return;
    nv2a_vk_present_stats(&is);
    if (since)
        xbox_HostLog("[NV2A-VK] the window in %u ms: %u pictures shown, %u passed over\n",
                     (unsigned)(now - since), is.shown - was.shown,
                     is.passed_over - was.passed_over);
    since = now;
    was = is;
}

static DWORD WINAPI present_thread(LPVOID unused)
{
    Picture *shown = NULL;
    unsigned count = 0;
    ULONGLONG at = 0, tick;             /* of the last show() */
    ULONGLONG drawn = 0;                /* of the title's last picture shown */
    int was = 0;                        /* and the panel's mode then */
    Nv2aVkAspect aspect = NV2A_VK_ASPECT_AUTO;   /* and what was asked for */
    int filter = 0, smooth = 0;
    unsigned crop = 0;

    (void)unused;
    for (;;) {
        Picture *pic;
        VkSurfaceCapabilitiesKHR c;
        VkExtent2D size;
        int ok, quiet, panel, overlay, again, shot, still;

        AcquireSRWLockExclusive(&s_lock);
        quiet = !oldest();
        ReleaseSRWLockExclusive(&s_lock);
        if (quiet) {
            SetEvent(p.idle);
            WaitForSingleObject(p.ready, QUIET_MS);
        }
        pic = next_picture();
        if (pic) {
            s_step_at = pic->queued;
            step(STEP_WAKE);
            p.last_w = pic->w;
            p.last_h = pic->h;
            p.last_rows = pic->rows;
        }
        ok = xbox_FramebufferWindowHandle() ? window_size(&c, &size) : -1;
        panel = panel_mode();
        overlay = xbox_FramebufferOverlayState();
        /* The last one again, with another panel or overlay, in a new size or on a
         * new surface. The panel rides on the title's pictures: one of its own would
         * take a refresh from the title's next, so it is drawn alone only once the
         * title stops. */
        tick = GetTickCount64();
        still = tick - drawn >= (panel & MENU || panel != was ? STILL_MS : PANEL_MS);
        again = ((panel != was || (panel && tick - at >= (panel & MENU ? MENU_MS : PANEL_MS)))
                 && still)
             || overlay == 2 || !p.chain
             || aspect != nv2a_vk_aspect_is() || filter != nv2a_vk_present_filter_is()
             || crop != nv2a_vk_present_overscan_is() || smooth != nv2a_vk_present_smooth_is()
             || (!pic && menu_another());
        nv2a_vk_settings_poll();
        shot_poll();
        if (s_shot.pending && !p.can_read && p.chain) {
            if (!s_shot.said++)
                xbox_HostLog("[NV2A-VK] shot: the window's pictures cannot be read back\n");
            s_shot.pending = 0;
        }
        shot = s_shot.pending ? 2 : 0;
        /* The title's next picture, or the last again if it has stopped drawing. */
        again |= shot && !pic && GetTickCount64() - s_shot.since >= SHOT_IDLE_MS;
        if (!p.lost && p.vsync != nv2a_vk_present_vsync_is()) {
            VkPresentModeKHR now = p.mode;

            choose_mode();
            if (ok > 0 && p.chain && p.mode != now) {
                ok = chain_make();
                again = 1;
            }
        }
        if (ok > 0 && p.chain && (size.width != p.size.width || size.height != p.size.height)) {
            ok = chain_make();
            again = 1;
        }
        if (!pic && (shown || overlay) && again && ok > 0) {
            aspect = nv2a_vk_aspect_is();
            filter = nv2a_vk_present_filter_is();
            crop = nv2a_vk_present_overscan_is();
            smooth = nv2a_vk_present_smooth_is();
            ok = show(shown, 0, panel, overlay, (s_watch && s_watch_every == 1) | shot);
            at = GetTickCount64();
            was = panel;
            AcquireSRWLockExclusive(&s_lock);
            s_stats.redrawn += ok > 0;
            ReleaseSRWLockExclusive(&s_lock);
        }
        if (pic && ok > 0) {
            aspect = nv2a_vk_aspect_is();
            filter = nv2a_vk_present_filter_is();
            crop = nv2a_vk_present_overscan_is();
            smooth = nv2a_vk_present_smooth_is();
            ok = show(pic, pic->frame, panel, overlay, (s_watch && count++ % s_watch_every == 0) | shot);
            at = GetTickCount64();
            if (ok > 0) {
                nv2a_perf_shown(pic->frame);
                late(pic->frame);
                drawn = at;
                say_shown(at);
            }
            was = panel;
        }
        if (pic) {
            AcquireSRWLockExclusive(&s_lock);
            if (ok > 0) {
                if (shown)
                    shown->state = RETIRED;
                pic->state = SHOWN;
                shown = pic;
                s_stats.shown++;
            } else {
                pic->state = RETIRED;
                s_stats.passed_over++;
            }
            ReleaseSRWLockExclusive(&s_lock);
        }
        if (ok < 0) {
            if (xbox_FramebufferWindowHandle())
                stop("the window or the card is lost");
            panel_stop();               /* closed, and the title goes on */
            xbox_FramebufferWindowOnKey(NULL);
#if defined(XBOXRECOMP_IMGUI)
            xbox_FramebufferWindowOnInput(NULL);
            xbox_PadHoldHandler(NULL);
            nv2a_vk_menu_show(0);
#endif
            InterlockedExchange(&p.closed, 1);
            SetEvent(p.idle);
            return 0;
        }
    }
}

/* ---- the executor's ------------------------------------------------------ */

static void window_opened(void *hwnd);

void nv2a_vk_present_start(VkInstance instance, VkPhysicalDevice phys, VkDevice dev,
                           uint32_t family, VkQueue queue, VkQueue draws_on, VkSemaphore timeline)
{
    VkPhysicalDeviceProperties props;

    vkGetPhysicalDeviceProperties(phys, &props);
    if (props.limits.timestampComputeAndGraphics)
        p.tick_ms = (double)props.limits.timestampPeriod / 1e6;
    p.instance = instance;
    p.phys = phys;
    p.dev = dev;
    p.family = family;
    p.queue = queue;
    p.draws_on = draws_on;
    p.shared = queue == draws_on;
    p.timeline = timeline;
    vkGetPhysicalDeviceMemoryProperties(phys, &p.mem);
    nv2a_vk_smooth_start(phys, dev, family);
    nv2a_vk_window_draw_start(phys, dev);
    if (getenv("RECOMP_NV2A_VK_PRESENT_DUMP"))
        nv2a_vk_present_watch(dump, 120);
    s_shot.file = getenv("RECOMP_NV2A_VK_SHOT");
    if (s_shot.file && !*s_shot.file)
        s_shot.file = NULL;
    if (s_shot.file) {                  /* lines from before this process (a relaunch) are done */
        struct __stat64 st;

        if (_stat64(s_shot.file, &st) == 0)
            s_shot.pos = st.st_size;
    }
    /* The window's pixels are ours from the start, the video overlay too:
     * until our first picture it shows nothing, never the title's memory. */
    xbox_FramebufferWindowSetExternal(3);
    xbox_FramebufferWindowOnOpen(window_opened);
}

/* RECOMP_PRESENT_VSYNC, `modes` of the window's, n of them. Fifo: each picture
 * has a refresh of its own, so a title as fast as the display is even. */
VkPresentModeKHR nv2a_vk_present_mode(const char *e, const VkPresentModeKHR *modes, uint32_t n)
{
    VkPresentModeKHR want[2] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_KHR };
    uint32_t k, i;

    if (e && (*e == '0' || strcmp(e, "immediate") == 0)) {
        want[0] = VK_PRESENT_MODE_IMMEDIATE_KHR;
        want[1] = VK_PRESENT_MODE_MAILBOX_KHR;
    } else if (e && strcmp(e, "mailbox") == 0) {
        want[0] = VK_PRESENT_MODE_MAILBOX_KHR;
    } else if (e && strcmp(e, "adaptive") == 0) {
        want[0] = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    }
    for (k = 0; k < 2; k++)
        for (i = 0; i < n; i++)
            if (modes[i] == want[k])
                return want[k];
    return VK_PRESENT_MODE_FIFO_KHR;
}

static const char *mode_name(VkPresentModeKHR mode)
{
    return mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox"
         : mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate"
         : mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? "adaptive" : "fifo";
}

static void choose_mode(void)
{
    VkPresentModeKHR m[16];
    uint32_t n = 16;

    if (vkGetPhysicalDeviceSurfacePresentModesKHR(p.phys, p.surface, &n, m) < 0)
        n = 0;
    p.vsync = nv2a_vk_present_vsync_is();
    p.mode = nv2a_vk_present_mode(s_vsyncs[p.vsync], m, n);
}

static const char *choose(void)
{
    VkSurfaceFormatKHR f[64];
    VkSurfaceCapabilitiesKHR c;
    uint32_t n = 64, i;

    if (vkGetPhysicalDeviceSurfaceFormatsKHR(p.phys, p.surface, &n, f) < 0 || !n)
        return "the window has no format";
    p.format.format = VK_FORMAT_UNDEFINED;
    for (i = 0; i < n; i++)
        if (f[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
            && (f[i].format == VK_FORMAT_B8G8R8A8_UNORM
                || (f[i].format == VK_FORMAT_R8G8B8A8_UNORM && !p.format.format)))
            p.format = f[i];
    if (!p.format.format)
        return "the window has no 8-bit format";
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(p.phys, p.surface, &c) != VK_SUCCESS
        || !(c.supportedUsageFlags & (p.draws ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                              : VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        || !alpha_of(&c))
        return "the window cannot be drawn or copied to";
    choose_mode();
    return NULL;
}

static const char *surface_make(void)
{
    VkBool32 can = VK_FALSE;
#if defined(_WIN32)
    VkWin32SurfaceCreateInfoKHR wi = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };

    wi.hinstance = GetModuleHandleA(NULL);
    wi.hwnd = p.window;
    if (vkCreateWin32SurfaceKHR(p.instance, &wi, NULL, &p.surface) != VK_SUCCESS) {
#else
    VkAndroidSurfaceCreateInfoKHR wi = { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };

    if (p.window)
        ANativeWindow_release(p.window);
    p.window = xbox_AndroidWindowAcquire();
    p.surface = VK_NULL_HANDLE;
    if (!p.window)
        return "the app has no window now";
    wi.window = p.window;
    if (vkCreateAndroidSurfaceKHR(p.instance, &wi, NULL, &p.surface) != VK_SUCCESS) {
#endif
        p.surface = VK_NULL_HANDLE;
        return "the window has no surface";
    }
    if (vkGetPhysicalDeviceSurfaceSupportKHR(p.phys, p.family, p.surface, &can) != VK_SUCCESS
        || !can)
        return "the card cannot draw in this window";
    return choose();
}

/* In place of the one lost, without a swap chain yet. 0: not now, and tried again at the
 * next look. -1: the card is lost too. */
static int surface_again(void)
{
    static int said;
    VkSurfaceFormatKHR format = p.format;
    const char *why;
    VkResult r;

    if (p.chain) {
        slots_wait();
        r = queues_idle();
        if (r != VK_SUCCESS)
            return -1;
        views_destroy();
        vkDestroySwapchainKHR(p.dev, p.chain, NULL);
        p.chain = VK_NULL_HANDLE;
    }
    if (p.surface)
        vkDestroySurfaceKHR(p.instance, p.surface, NULL);
    why = surface_make();
    if (!why && p.format.format != format.format)
        why = "its format is another";          /* the panel's pipeline has the first */
    if (why) {
        p.format = format;
        if (!said++)
            xbox_HostLog("[NV2A-VK] the window's surface is lost, and no new one yet: %s\n",
                         why);
        return 0;
    }
    p.lost = said = 0;
    xbox_HostLog("[NV2A-VK] the window's surface was lost: made again\n");
    return 1;
}

static const char *slot_make(Slot *s)
{
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };

    pi.queueFamilyIndex = p.family;
    if (vkCreateCommandPool(p.dev, &pi, NULL, &s->pool) != VK_SUCCESS)
        return "no command pool";
    ai.commandPool = s->pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (vkAllocateCommandBuffers(p.dev, &ai, &s->cmd) != VK_SUCCESS
        || vkCreateFence(p.dev, &fi, NULL, &s->fence) != VK_SUCCESS
        || vkCreateSemaphore(p.dev, &si, NULL, &s->acquired) != VK_SUCCESS)
        return "no command buffer";
    if (p.tick_ms > 0.0) {
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };

        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2;
        if (vkCreateQueryPool(p.dev, &qi, NULL, &s->clock) != VK_SUCCESS)
            s->clock = VK_NULL_HANDLE;
    }
    return NULL;
}

/* Esc: the settings menu, or shuts either. F1: the developer options. F10: the
 * performance panel. F7: upscaled textures on and off, saved as from the menu. F8: a
 * frame capture, when capture is on (RECOMP_FRAME_CAPTURE, or the menu). Pause: an
 * audio mark, and a file of the last frames (nv2a_late.h). */
static int key_pressed(unsigned key)
{
    if (key == VK_F7) {
        nv2a_vk_setting_choose(NV2A_VK_SET_TEXTURE_UPSCALE, !nv2a_vk_texture_upscale_is());
        return 1;
    }
    if (key == VK_F8 && nv2a_capture_on()) {
        nv2a_capture_request();
        return 1;
    }
#if defined(XBOXRECOMP_IMGUI)
    if (key == VK_F10) {
        nv2a_vk_panel_next();
        return 1;
    }
    if (key == VK_ESCAPE) {
        nv2a_vk_menu_show(nv2a_vk_menu_open() ? 0 : NV2A_VK_MENU_SETTINGS);
        return 1;
    }
    if (key == VK_F1) {
        nv2a_vk_menu_show(nv2a_vk_menu_open() == NV2A_VK_MENU_DEBUG ? 0 : NV2A_VK_MENU_DEBUG);
        return 1;
    }
    if (key == VK_PAUSE) {
        nv2a_vk_audio_mark();
        nv2a_late_mark();
        return 1;
    }
#endif
    (void)key;
    return 0;
}

#if defined(XBOXRECOMP_IMGUI)
/* Back held on a pad (pad_hold.h) is Esc, sent to the window: the menu is its
 * thread's. */
static int pad_menu(void)
{
    nv2a_vk_menu_by_pad();
#if defined(_WIN32)
    return PostMessageA(p.window, WM_KEYDOWN, VK_ESCAPE, 0);
#else
    return xbox_AndroidWindowPress(VK_ESCAPE);
#endif
}
#endif

#if defined(__ANDROID__) && defined(XBOXRECOMP_IMGUI)
/* A touch: a frame capture, or in the window's pixels, to the menu's. */
static int touched(unsigned message, uintptr_t w, intptr_t l)
{
    const VkExtent2D from = p.window_size, to = p.size;

    if (message == WM_LBUTTONDOWN && nv2a_vk_capture_touch())
        return 1;
    if (message >= WM_MOUSEMOVE && message <= WM_LBUTTONUP && from.width && from.height)
        l = MAKELONG((uint32_t)(short)LOWORD(l) * to.width / from.width,
                     (uint32_t)(short)HIWORD(l) * to.height / from.height);
    return nv2a_vk_menu_message(message, w, l);
}
#endif

void nv2a_vk_present_close(void)
{
#if defined(_WIN32)
    if (p.window)
        PostMessageA(p.window, WM_CLOSE, 0, 0);
#elif defined(__ANDROID__)
    xbox_AndroidWindowClose();
#endif
}

/* The first one. Android may have taken the window back already (its user left, the screen
 * is locked): then the next one, for as long as nv2a_vk_window_wait's caller lets it. */
static const char *surface_first(void)
{
    const char *why = surface_make();

#if defined(__ANDROID__)
    while (why && !xbox_AndroidWindowIs(p.window)) {
        if (p.surface)
            vkDestroySurfaceKHR(p.instance, p.surface, NULL);
        p.surface = VK_NULL_HANDLE;
        Sleep(20);
        why = surface_make();
    }
#endif
    return why;
}

static const char *open_window(void)
{
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkSemaphoreTypeCreateInfo ti = { VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
    const char *why, *size, *draws;
    uint32_t i;
    HANDLE th;

#define NEED_I(name) \
    if (!(name = (PFN_##name)vkGetInstanceProcAddr(p.instance, #name))) \
        return "no " #name;
#define NEED_D(name) \
    if (!(name = (PFN_##name)vkGetDeviceProcAddr(p.dev, #name))) \
        return "no " #name;
    CHAIN_INSTANCE(NEED_I)
    CHAIN_DEVICE(NEED_D)
    draws = getenv("RECOMP_PRESENT_DRAW");
#if defined(__ANDROID__)
    p.draws = !draws || strcmp(draws, "0");
#else
    p.draws = draws && !strcmp(draws, "1");
#endif
    why = surface_first();
    if (why)
        return why;
    for (i = 0; i < SLOTS; i++) {
        why = slot_make(&p.slot[i]);
        if (why)
            return why;
    }
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    si.pNext = &ti;
    if (vkCreateSemaphore(p.dev, &si, NULL, &p.blits) != VK_SUCCESS)
        return "no semaphore";
    size = getenv("RECOMP_PRESENT_SIZE");
    p.whole = size && !strcmp(size, "window");
    p.last_w = 640;
    p.last_h = p.last_rows = 480;
    if (chain_make() < 0)
        return "no swap chain";
    p.ready = CreateEventA(NULL, FALSE, FALSE, NULL);
    p.idle = CreateEventA(NULL, FALSE, FALSE, NULL);
    th =p.ready && p.idle ? CreateThread(NULL, 0, present_thread, NULL, 0, NULL) : NULL;
    if (!th)
        return "no thread";
    CloseHandle(th);
    xbox_FramebufferWindowOnKey(key_pressed);
#if defined(XBOXRECOMP_IMGUI)
#if defined(__ANDROID__)
    xbox_FramebufferWindowOnInput(touched);
#else
    xbox_FramebufferWindowOnInput(nv2a_vk_menu_message);
#endif
    xbox_PadHoldHandler(pad_menu);
#endif
    nv2a_vk_settings_window();
    xbox_HostLog("[NV2A-VK] presenting with Vulkan: %ux%u, %s, %s queue\n", p.size.width,
                 p.size.height, mode_name(p.mode), p.shared ? "the only" : on_own() ? "its own" : "the title's");
    return NULL;
}

/* 0: not started, 1: opening, 2: open (or closed since), 3: it failed. */
static volatile LONG s_opening;
static const char *s_why;               /* 3's */
static volatile LONG s_waited;          /* by nv2a_vk_window_wait, which says it */

static DWORD WINAPI open_thread(LPVOID unused)
{
    const char *why;

    (void)unused;
    p.opened = 1;                       /* before the present thread starts */
    why = open_window();
    s_why = why;
    InterlockedExchange(&s_opening, why ? 3 : 2);
    if (why && !s_waited)
        stop(why);
    return 0;
}

/* Surface, swap chain and present thread take the driver a few hundred ms
 * the first time (it loads its window-system half). Made when the window is,
 * on a thread of their own, as D3D11's are: never on a flip's path, where a
 * movie player that times from its first picture stays behind for good.
 * Pictures before they are done are not shown. */
static void window_opened(void *hwnd)
{
    HANDLE th;

    if (InterlockedCompareExchange(&s_opening, 1, 0) != 0)
        return;
#if defined(_WIN32)
    p.window = (HWND)hwnd;
#else
    (void)hwnd;                         /* surface_make takes the one there is */
#endif
    th = CreateThread(NULL, 0, open_thread, NULL, 0, NULL);
    if (!th) {
        stop("no thread to open the window with");
        return;
    }
    CloseHandle(th);
}

const char *nv2a_vk_window_wait(unsigned ms)
{
    ULONGLONG from = GetTickCount64();
    LONG now;

    if (!p.dev || !getenv("RECOMP_FB_WINDOW"))
        return NULL;
    InterlockedExchange(&s_waited, 1);
    while ((now = InterlockedCompareExchange(&s_opening, 0, 0)) < 2) {
        if (GetTickCount64() - from >= ms)
            return "no window in time";
        Sleep(1);
    }
    return now == 3 ? s_why : NULL;
}

int nv2a_vk_present_on(void)
{
    /* An acquire: what open_thread made is seen with it. */
    return InterlockedCompareExchange(&s_opening, 2, 2) == 2 && !p.closed;
}

/* The format can be read by the palette's pass. */
static int can_sample(VkFormat format)
{
    VkFormatProperties fp;

    vkGetPhysicalDeviceFormatProperties(p.phys, format, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
}

static int image_make(Picture *pic, VkFormat format, uint32_t w, uint32_t h,
                      VkImageUsageFlags usage);

static int picture_make(Picture *pic, VkFormat format, uint32_t w, uint32_t h)
{
    return image_make(pic, format, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                      | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                      | (can_sample(format) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0));
}

static int image_make(Picture *pic, VkFormat format, uint32_t w, uint32_t h,
                      VkImageUsageFlags usage)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements req;

    if (pic->image) {
        vkDestroyImage(p.dev, pic->image, NULL);
        vkFreeMemory(p.dev, pic->mem, NULL);
        pic->image = VK_NULL_HANDLE;
    }
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    if (vkCreateImage(p.dev, &ci, NULL, &pic->image) != VK_SUCCESS) {
        pic->image = VK_NULL_HANDLE;
        return 0;
    }
    vkGetImageMemoryRequirements(p.dev, pic->image, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_for(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX
        || vkAllocateMemory(p.dev, &ai, NULL, &pic->mem) != VK_SUCCESS) {
        vkDestroyImage(p.dev, pic->image, NULL);
        pic->image = VK_NULL_HANDLE;
        return 0;
    }
    vkBindImageMemory(p.dev, pic->image, pic->mem, 0);
    pic->format = format;
    pic->w = w;
    pic->h = h;
    return 1;
}

int nv2a_vk_present_shown(uint32_t w, uint32_t h, uint32_t *out_w, uint32_t *out_h)
{
    VkOffset3D to[2], from[2];
    VkExtent2D size = p.size;           /* the thread's: of a moment ago at worst */

    if (!size.width || !size.height)
        return 0;
    nv2a_vk_present_fit(size.width, size.height, aspect_now(), w, h, h, 0, to, from);
    if (to[1].x <= to[0].x || to[1].y <= to[0].y)
        return 0;
    *out_w = (uint32_t)(to[1].x - to[0].x);
    *out_h = (uint32_t)(to[1].y - to[0].y);
    return 1;
}

int nv2a_vk_present_take(VkFormat format, uint32_t w, uint32_t h, VkImage *image)
{
    Picture *pic = NULL;
    uint32_t i;

    AcquireSRWLockExclusive(&s_lock);
    collect();
    for (i = 0; i < PICTURES; i++) {
        Picture *q = &s_pic[i];

        if (q->state != FREE)
            continue;
        if (!pic)
            pic = q;
        if (q->image && q->format == format && q->w == w && q->h == h) {
            pic = q;
            break;
        }
    }
    if (!pic) {
        /* The one waiting the longest gives way. Its image may still be copied
         * into, by commands ahead of the ones that will now. */
        pic = oldest();
        if (pic && (pic->format != format || pic->w != w || pic->h != h))
            pic = NULL;
        s_stats.passed_over++;
    }
    if (pic)
        pic->state = TAKEN;
    ReleaseSRWLockExclusive(&s_lock);
    if (!pic)
        return -1;
    if ((!pic->image || pic->format != format || pic->w != w || pic->h != h)
        && !picture_make(pic, format, w, h)) {
        nv2a_vk_present_drop((int)(pic - s_pic));
        return -1;
    }
    *image = pic->image;
    return (int)(pic - s_pic);
}

void nv2a_vk_present_show(int picture, uint64_t number, uint32_t rows, uint32_t frame)
{
    Picture *pic = &s_pic[picture];

    AcquireSRWLockExclusive(&s_lock);
    pic->number = number;
    pic->blit = 0;
    pic->rows = rows ? rows : 1;
    pic->frame = frame;
    pic->order = ++s_order;
    pic->queued = xbox_HostNowNs();
    pic->state = QUEUED;
    ReleaseSRWLockExclusive(&s_lock);
    SetEvent(p.ready);
}

void nv2a_vk_present_drop(int picture)
{
    AcquireSRWLockExclusive(&s_lock);
    s_pic[picture].number = s_pic[picture].blit = 0;
    s_pic[picture].state = FREE;
    ReleaseSRWLockExclusive(&s_lock);
}

void nv2a_vk_present_wait(void)
{
    while (p.opened && !p.closed) {
        int busy = 0;
        uint32_t i;

        AcquireSRWLockExclusive(&s_lock);
        for (i = 0; i < PICTURES; i++)
            busy |= s_pic[i].state == QUEUED || s_pic[i].state == HELD;
        ReleaseSRWLockExclusive(&s_lock);
        if (!busy)
            return;
        WaitForSingleObject(p.idle, 20);
    }
}

void nv2a_vk_present_stats(Nv2aVkPresentStats *out)
{
    AcquireSRWLockExclusive(&s_lock);
    *out = s_stats;
    ReleaseSRWLockExclusive(&s_lock);
}

#else   /* other hosts: not done yet */

int nv2a_vk_present_possible(void) { return 0; }
int nv2a_vk_present_can(VkInstance instance, VkPhysicalDevice phys, uint32_t family)
{
    (void)instance; (void)phys; (void)family;
    return 1;
}
const char *const *nv2a_vk_present_instance_extensions(uint32_t *n) { *n = 0; return NULL; }
const char *const *nv2a_vk_present_device_extensions(uint32_t *n) { *n = 0; return NULL; }
void nv2a_vk_present_start(VkInstance instance, VkPhysicalDevice phys, VkDevice dev,
                           uint32_t family, VkQueue queue, VkQueue draws_on, VkSemaphore timeline)
{
    (void)instance; (void)phys; (void)dev; (void)family; (void)queue; (void)draws_on;
    (void)timeline;
}
void nv2a_vk_present_lock(int always) { (void)always; }
void nv2a_vk_present_unlock(int always) { (void)always; }
int nv2a_vk_present_on(void) { return 0; }
const char *nv2a_vk_window_wait(unsigned ms) { (void)ms; return NULL; }
int nv2a_vk_present_take(VkFormat format, uint32_t w, uint32_t h, VkImage *image)
{
    (void)format; (void)w; (void)h; (void)image;
    return -1;
}
void nv2a_vk_present_show(int picture, uint64_t number, uint32_t rows, uint32_t frame)
{
    (void)picture; (void)number; (void)rows; (void)frame;
}
void nv2a_vk_present_drop(int picture) { (void)picture; }
int nv2a_vk_present_shown(uint32_t w, uint32_t h, uint32_t *out_w, uint32_t *out_h)
{
    (void)w; (void)h; (void)out_w; (void)out_h;
    return 0;
}
int nv2a_vk_present_scale(void) { return 1; }
void nv2a_vk_present_wait(void) {}
void nv2a_vk_present_stats(Nv2aVkPresentStats *out) { memset(out, 0, sizeof *out); }
void nv2a_vk_present_watch(void (*fn)(const uint32_t *px, uint32_t w, uint32_t h),
                           unsigned every)
{
    (void)fn; (void)every;
}

#endif
