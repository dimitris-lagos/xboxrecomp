/* The pipelines and the threads that compile them (nv2a_vk_pipelines.h). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "nv2a_backend_services.h"
#include "nv2a_vk_pipeline_cache.h"
#include "platform/recomp_exit_hook.h"
#include "nv2a_vk_pipelines.h"
#include "nv2a_vk_progress.h"
#include "nv2a_vk_unroll.h"

#define OWN_WORDS 50u           /* the shaders' constants, */
#define KEY_WORDS (OWN_WORDS + 1u)      /* and the vertex program's number */
#define VERTEX_PROGRAMS 1024u
#define PIPELINES 8192u
#define OWN_MOST  4096u         /* of those, the states' own */

/* What is drawn now lacks its own; then what any draw may need; then what a quality
 * asked for will. */
enum { FOR_A_DRAW = 0, GENERAL, FOR_NEXT, PRIORITIES };
enum { IDLE = 0, QUEUED, MAKING, READY, FAILED };

struct Nv2aVkPipeline {
    uint64_t hash, key;         /* hash 0: free */
    uint32_t words[KEY_WORDS];
    int own;                    /* has the state's words as constants; else it reads them */
    VkPipeline pipeline;        /* once it is READY */
    volatile LONG state;
    /* With s.lock: */
    int priority;
    uint32_t batch;             /* compiled ahead, with others (s.batch) */
    int drawn;                  /* said by drawn_with(); the executor's thread */
    Nv2aVkPipeline *after;      /* in its queue */
    ULONGLONG since;            /* when it was queued, */
    uint32_t since_frame;       /* and s.frame then */
    uint64_t pixels;            /* shaded in a frame instead of by it */
    uint32_t seen;              /* that frame; 0: none was counted yet */
};

static Nv2aVkPipelinesCard s_card;
static VkPipelineCache s_cache;
/* The executor's thread adds them; any thread compiles them. */
static Nv2aVkPipeline s_pipes[PIPELINES];
static uint32_t s_owns;
static volatile LONG s_how = NV2A_VK_COMPILE_ASYNC;
static int s_ahead;             /* RECOMP_NV2A_VK_PREPARE, in a title's run */

static struct {
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE work;    /* something to compile, or more threads may */
    CONDITION_VARIABLE made;    /* one is compiled */
    Nv2aVkPipeline *first[PRIORITIES], *last[PRIORITIES];
    uint32_t threads;           /* there are */
    uint32_t busy;              /* threads compiling, the executor's too */
    LONG allowed;               /* to compile now */
    volatile LONG own_due, own_made;
    uint32_t batch;             /* the general ones compiled ahead last: */
    volatile LONG batch_count, batch_done;
    volatile LONG unsaved;      /* compiled since the cache's file was written */
    int by_pixels;
    uint32_t frame;             /* the last the card was done with */
} s;

static double now_ms(void) { return (double)xbox_HostNowNs() / 1e6; }

static void say_once(int *said, const char *what, uint32_t value)
{
    if (!*said)
        fprintf(stderr, "[NV2A-VK] %s (0x%X)\n", what, value);
    *said = 1;
}

/* ---- what a pipeline is for ---------------------------------------------- */

static VkBlendFactor blend_factor(uint32_t f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}

/* A surface with no alpha reads as 1. */
static VkBlendFactor without_alpha(VkBlendFactor f)
{
    return f == VK_BLEND_FACTOR_DST_ALPHA ? VK_BLEND_FACTOR_ONE
         : f == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA
           || f == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE ? VK_BLEND_FACTOR_ZERO : f;
}

static VkBlendOp blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

VkPrimitiveTopology nv2a_vk_topology(uint64_t key)
{
    static const VkPrimitiveTopology topologies[3] = {
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST
    };

    return topologies[(key >> KEY_TOPO) & 3];
}

uint64_t nv2a_vk_pipeline_key(uint32_t topo, uint32_t mask, int blend, uint32_t src,
                              uint32_t dst, uint32_t eq, int zeta, int depth_clamp,
                              int program, uint32_t cls, int two_sided)
{
    uint64_t k = 1u | (uint64_t)topo << KEY_TOPO | (zeta ? KEY_ZETA : 0u)
               | (depth_clamp ? KEY_DEPTH_CLAMP : 0u) | (program ? KEY_PROGRAM : 0u)
               | (uint64_t)cls << KEY_CLASS | (two_sided ? KEY_TWO_SIDED : 0u);

    if (blue_first(cls))
        mask = (mask & ~5u) | (mask & 4u) >> 2 | (mask & 1u) << 2;
    if (cls == C_1555)                          /* the bit is not alpha's */
        mask &= 7u;
    k |= (uint64_t)mask << KEY_MASK;
    if (blend) {
        VkBlendFactor from = blend_factor(src), to = blend_factor(dst);

        if (cls == C_1555) {
            from = without_alpha(from);
            to = without_alpha(to);
        }
        k |= KEY_BLEND | (uint64_t)from << KEY_BLEND_SRC | (uint64_t)to << KEY_BLEND_DST
           | (uint64_t)blend_op(eq) << KEY_BLEND_OP;
    }
    return k;
}

/* The state's words, in the order of state.glsl's constants; 0 where they decide
 * nothing, so that fewer differ. */
static void state_words(const GpuDraw *d, uint32_t *w)
{
    uint32_t i, n = d->control & 0xF, planes = 0, earlier = 0, vectors = 0, depths = 0;

    memset(w, 0, OWN_WORDS * sizeof *w);
    for (i = 0; i < 4; i++) {
        uint32_t mode = (d->stage_program >> (5 * i)) & 0x1F;

        planes |= mode == 5;
        earlier |= mode == 6 || mode == 7 || (mode >= 9 && mode <= 18);
        vectors |= (mode >= 9 && mode <= 14) || mode == 17 || mode == 18;
        w[42 + i] = d->stage[i].kind;
        w[46 + i] = d->stage[i].flags;
        depths |= d->stage[i].flags & 4;
    }
    w[1] = d->stage_program & 0xFFFFF;
    w[2] = earlier ? d->other_stage & 0xFF0000 : 0;
    w[3] = planes ? d->clip_plane & 0xFFFF : 0;
    w[4] = d->flags & 0xFEFD;               /* the fragment's program's bits */
    for (i = 0; i < 20; i += 5)
        if (((d->stage_program >> i) & 0x1F) == 10)
            w[4] |= d->flags & FLAG_RECIPROCAL;
    w[4] |= d->flags & (FLAG_RANGE | FLAG_FADED);
    w[5] = d->alpha_func;
    w[8] = vectors ? d->dot_mapping & 0x777 : 0;
    w[9] = depths ? d->shadow_func & 7 : 0;
    if (!(d->flags & 1))
        return;
    if (n > 8)
        n = 8;
    w[0] = n | (d->control & 0x11100);
    w[6] = d->final0;
    w[7] = d->final1;
    memcpy(&w[10], d->color_icw, n * 4);
    memcpy(&w[18], d->alpha_icw, n * 4);
    memcpy(&w[26], d->color_ocw, n * 4);
    memcpy(&w[34], d->alpha_ocw, n * 4);
}

/* ---- the vertex programs -------------------------------------------------- */

/* The executor's thread adds them; one is there before a pipeline that has it is queued. */
static struct { uint64_t hash; uint32_t count; uint32_t (*ins)[4]; } s_programs[VERTEX_PROGRAMS];
static uint32_t s_program_count;

uint32_t nv2a_vk_vertex_program(const uint32_t (*ins)[4], uint32_t count)
{
    static int said, asked, interpret;
    uint64_t hash = count;
    uint32_t i;

    if (!asked) {
        const char *e = getenv("RECOMP_NV2A_VK_VERTEX_PROGRAMS");

        interpret = e && strcmp(e, "interpret") == 0;
        asked = 1;
    }
    if (interpret || !count)
        return 0;
    for (i = 0; i < count * 4; i++) {
        hash = (hash ^ ins[0][i]) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 29;
    }
    for (i = 0; i < s_program_count; i++)
        if (s_programs[i].hash == hash && s_programs[i].count == count
            && !memcmp(s_programs[i].ins, ins, count * sizeof *ins))
            return i + 1;
    if (i == VERTEX_PROGRAMS) {
        say_once(&said, "too many vertex programs, the rest are interpreted", i);
        return 0;
    }
    s_programs[i].ins = malloc(count * sizeof *ins);
    if (!s_programs[i].ins)
        return 0;
    memcpy(s_programs[i].ins, ins, count * sizeof *ins);
    s_programs[i].hash = hash;
    s_programs[i].count = count;
    return s_program_count = i + 1;
}

/* The vertex shader of a key with that program compiled in, for the caller to destroy;
 * 0: the interpreter has to do. Any thread. */
static VkShaderModule shader_with(uint64_t k, uint32_t program)
{
    static int said;
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule out = VK_NULL_HANDLE;
    const uint32_t *code = k & KEY_EXACT ? s_card.x_prog.code
                         : k & KEY_RECIPROCAL ? s_card.w_prog.code : s_card.prog.code;
    size_t words = k & KEY_EXACT ? s_card.x_prog.words
                 : k & KEY_RECIPROCAL ? s_card.w_prog.words : s_card.prog.words;
    uint32_t *own;

    if (!program || !code)
        return VK_NULL_HANDLE;
    own = nv2a_vk_unroll(code, words, (const uint32_t (*)[4])s_programs[program - 1].ins,
                         s_programs[program - 1].count, &words);
    if (!own) {
        say_once(&said, "a vertex program is interpreted: it could not be unrolled", program);
        return VK_NULL_HANDLE;
    }
    ci.codeSize = words * 4;
    ci.pCode = own;
    if (vkCreateShaderModule(s_card.dev, &ci, NULL, &out) != VK_SUCCESS)
        out = VK_NULL_HANDLE;
    free(own);
    return out;
}

/* ---- compiling one -------------------------------------------------------- */

/* The fragment shader, or the vertex shader, a key draws with. */
static VkShaderModule shader_for(uint64_t k, int fragment)
{
    if (fragment && (k & KEY_EXACT)) {
        if (k & KEY_EACH)
            return k & KEY_DEPTH_REPLACE ? s_card.sh.x_each_depth_frag : s_card.sh.x_each_frag;
        if (k & KEY_DEPTH_REPLACE)
            return s_card.sh.x_depth_frag;
        return k & KEY_CUTOUT ? s_card.sh.x_cutout_frag : s_card.sh.x_frag;
    }
    if (fragment) {
        if (k & KEY_EACH)
            return k & KEY_DEPTH_REPLACE ? s_card.sh.each_depth_frag : s_card.sh.each_frag;
        if (k & KEY_DEPTH_REPLACE)
            return s_card.sh.depth_frag;
        return k & KEY_CUTOUT ? s_card.sh.cutout_frag : s_card.sh.frag;
    }
    if (k & KEY_EXACT) {
        if (k & KEY_FIXED)
            return s_card.sh.x_fixed;
        return k & KEY_PROGRAM ? s_card.sh.x_prog : s_card.sh.x_vert;
    }
    if (k & KEY_FIXED)
        return k & KEY_RECIPROCAL ? s_card.sh.w_fixed : s_card.sh.fixed;
    if (k & KEY_RECIPROCAL)
        return k & KEY_PROGRAM ? s_card.sh.w_prog : s_card.sh.w_vert;
    return k & KEY_PROGRAM ? s_card.sh.prog : s_card.sh.vert;
}


/* With the state's words, or for any state: all of it (PART_ALL), or a library of
 * what makes the vertices, shades the fragments or puts them out. Any thread. */
enum { PART_ALL = 0, PART_VERTICES, PART_FRAGMENT, PART_OUTPUT };
static VkPipeline pipeline_part(uint64_t k, const uint32_t *words, int part)
{
    static const VkDynamicState dynamic[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_LINE_WIDTH,
        VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT,
        VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT, VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT
    };
    VkPipelineShaderStageCreateInfo st[2];
    VkVertexInputBindingDescription vb = { 0, sizeof(Nv2aVshOutput),
                                           VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[11];
    VkPipelineVertexInputStateCreateInfo vi =
        { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia =
        { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp =
        { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs =
        { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineRasterizationLineStateCreateInfoEXT ls =
        { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT };
    VkPipelineMultisampleStateCreateInfo ms =
        { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds =
        { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState at;
    VkPipelineColorBlendStateCreateInfo cb =
        { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy =
        { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rc = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineLibraryCreateInfoEXT lib =
        { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipeline out = VK_NULL_HANDLE;
    uint32_t constants[2 + OWN_WORDS];
    VkSpecializationMapEntry entry[2 + OWN_WORDS];
    /* No more bytes than are set: drivers look a pipeline up by all of them. */
    uint32_t count = words ? 2 + OWN_WORDS : 2;
    VkSpecializationInfo si = { count, entry, count * sizeof *constants, constants };
    VkShaderModule own = VK_NULL_HANDLE;
    VkResult made;
    double from;
    uint32_t i;

    constants[0] = (k & KEY_TWO_SIDED) != 0;
    constants[1] = words != NULL;
    if (words)
        memcpy(&constants[2], words, OWN_WORDS * sizeof *words);
    for (i = 0; i < si.mapEntryCount; i++) {
        entry[i].constantID = i;
        entry[i].offset = i * 4;
        entry[i].size = 4;
    }
    memset(st, 0, sizeof st);
    for (i = 0; i < 2; i++) {
        st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[i].module = shader_for(k, i);
        st[i].pName = "main";
        st[i].pSpecializationInfo = &si;
    }
    if (words && (own = shader_with(k, words[OWN_WORDS])) != VK_NULL_HANDLE)
        st[0].module = own;
    for (i = 0; i < 11; i++) {
        va[i].location = i;
        va[i].binding = 0;
        va[i].format = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[i].offset = i * 16;
    }
    if (!(k & KEY_PROGRAM)) {           /* program.vert reads the buffer itself */
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &vb;
        vi.vertexAttributeDescriptionCount = 11;
        vi.pVertexAttributeDescriptions = va;
    }
    ia.topology = nv2a_vk_topology(k);
    vp.viewportCount = vp.scissorCount = 1;
    rs.depthClampEnable = (k & KEY_DEPTH_CLAMP) != 0;
    rs.polygonMode = (VkPolygonMode)((k >> KEY_FILL) & 3);
    if (k & KEY_SMOOTH) {
        ls.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
        rs.pNext = &ls;
    }
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(1u << ((k >> KEY_SAMPLES) & 3));
    ms.sampleShadingEnable = (k & KEY_EACH) != 0;
    ms.minSampleShading = 1.0f;
    memset(&at, 0, sizeof at);
    cb.attachmentCount = (k & KEY_NOTHING) == 0;
    cb.pAttachments = &at;
    cb.logicOpEnable = (k >> KEY_LOGIC) & 1;
    cb.logicOp = (VkLogicOp)((k >> (KEY_LOGIC + 1)) & 0xF);
    dy.dynamicStateCount = sizeof dynamic / sizeof dynamic[0];
    dy.pDynamicStates = dynamic;
    rc.colorAttachmentCount = (k & KEY_NOTHING) == 0;
    rc.pColorAttachmentFormats = &s_card.formats[(k >> KEY_CLASS) & 7];
    if (k & KEY_ZETA)
        rc.depthAttachmentFormat = rc.stencilAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    ci.pNext = &rc;
    ci.stageCount = 2;
    ci.pStages = st;
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = s_card.layout;
    if (part != PART_ALL) {
        ci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        rc.pNext = &lib;
        ci.stageCount = part != PART_OUTPUT;
        ci.pStages = &st[part == PART_FRAGMENT];
        lib.flags = part == PART_FRAGMENT ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT
                  : part == PART_OUTPUT
                    ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT
                    : VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT
                      | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
    }
    from = now_ms();
    made = vkCreateGraphicsPipelines(s_card.dev, s_cache, 1, &ci, NULL, &out);
    if (own)
        vkDestroyShaderModule(s_card.dev, own, NULL);
    if (s_card.log_slow && now_ms() - from >= 100.0)
        fprintf(stderr, "[NV2A-VK] a slow pipeline: %012llX%s, part %d, %.0f ms\n",
                (unsigned long long)k, words ? " of a state's own" : "", part, now_ms() - from);
    return made == VK_SUCCESS ? out : VK_NULL_HANDLE;
}

/* Those that read the state share their parts, where the card can: a fragment part takes
 * half a second to compile. The parts are kept, as what is linked from them still uses
 * them (NVIDIA's driver crashes at the draw otherwise). */
static VkPipeline shared_part(uint64_t k, int part)
{
    enum { MOST = 256 };
    struct Shared { uint64_t key; VkPipeline pipeline; volatile LONG made; };
    static struct Shared all[PART_OUTPUT + 1][MOST];
    struct Shared *shared = all[part];
    static SRWLOCK lock = SRWLOCK_INIT;
    /* What of a key pipeline_part() makes each part with. */
    static const uint64_t sees[PART_OUTPUT + 1] = {
        [PART_VERTICES] = 3ull << KEY_TOPO | KEY_DEPTH_CLAMP | KEY_PROGRAM | KEY_TWO_SIDED
                        | 3ull << KEY_FILL | KEY_SMOOTH | KEY_RECIPROCAL | KEY_FIXED | KEY_EXACT,
        [PART_FRAGMENT] = KEY_TWO_SIDED | 3ull << KEY_SAMPLES | KEY_DEPTH_REPLACE
                        | KEY_CUTOUT | KEY_EACH | KEY_EXACT,
        [PART_OUTPUT]   = KEY_ZETA | 7ull << KEY_CLASS | 0x1Full << KEY_LOGIC
                        | 3ull << KEY_SAMPLES | KEY_EACH | KEY_NOTHING,
    };
    uint64_t of = (k & sees[part]) | 1;
    uint32_t i;
    int mine;

    AcquireSRWLockExclusive(&lock);
    for (i = 0; i < MOST && shared[i].key && shared[i].key != of; i++)
        ;
    if (i == MOST) {                    /* there are fewer of them */
        ReleaseSRWLockExclusive(&lock);
        return VK_NULL_HANDLE;
    }
    mine = !shared[i].key;
    shared[i].key = of;
    ReleaseSRWLockExclusive(&lock);
    if (mine) {
        shared[i].pipeline = pipeline_part(of, NULL, part);
        InterlockedExchange(&shared[i].made, 1);
    }
    while (!shared[i].made)             /* another thread is at it */
        Sleep(1);
    return shared[i].pipeline;
}

/* The parts are all libraries and the last call only links them, as DXVK does. With the
 * output's state in that call instead, Mesa before 26.3.3 lost it: nothing was drawn, or
 * in wrong colours. */
static VkPipeline pipeline_linked(uint64_t k)
{
    VkPipelineLibraryCreateInfoKHR use = { VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipeline parts[3], out = VK_NULL_HANDLE;

    parts[0] = shared_part(k, PART_VERTICES);
    parts[1] = shared_part(k, PART_FRAGMENT);
    parts[2] = shared_part(k, PART_OUTPUT);
    use.libraryCount = 3;
    use.pLibraries = parts;
    ci.pNext = &use;
    ci.layout = s_card.layout;
    if (parts[0] && parts[1] && parts[2]
        && vkCreateGraphicsPipelines(s_card.dev, s_cache, 1, &ci, NULL, &out) != VK_SUCCESS)
        out = VK_NULL_HANDLE;
    return out;
}

/* One that reads the state. Any thread. */
static VkPipeline pipeline_general(uint64_t k)
{
    VkPipeline out = s_card.has_parts ? pipeline_linked(k) : VK_NULL_HANDLE;

    return out ? out : pipeline_part(k, NULL, PART_ALL);
}

/* The card's compiled pipelines, from the last time. */
static void cache_open(void)
{
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    Nv2aVkPipelineCacheOf of = { s_card.props->vendorID, s_card.props->deviceID, { 0 } };
    void *data;

    memcpy(of.uuid, s_card.props->pipelineCacheUUID, sizeof of.uuid);
    data = nv2a_vk_pipeline_cache_read(nv2a_vk_pipeline_cache_path(), &of, &ci.initialDataSize);
    ci.pInitialData = data;
    if (vkCreatePipelineCache(s_card.dev, &ci, NULL, &s_cache) != VK_SUCCESS)
        s_cache = VK_NULL_HANDLE;
    free(data);
}

/* And for the next, if any is new. Any thread; on return the file has them, whoever
 * wrote it. Not one still being compiled: the process may be ending. */
void nv2a_vk_pipeline_cache_flush(void)
{
    static SRWLOCK saving = SRWLOCK_INIT;
    size_t n = 0;
    void *data = NULL;
    int ok;

    if (!s_cache || !*nv2a_vk_pipeline_cache_path())
        return;
    AcquireSRWLockExclusive(&saving);
    if (InterlockedExchange(&s.unsaved, 0)) {
        ok = vkGetPipelineCacheData(s_card.dev, s_cache, &n, NULL) == VK_SUCCESS;
        n += 1u << 20;                  /* others go on adding to it */
        ok = ok && (data = malloc(n)) != NULL
            && vkGetPipelineCacheData(s_card.dev, s_cache, &n, data) == VK_SUCCESS
            && nv2a_vk_pipeline_cache_write(nv2a_vk_pipeline_cache_path(), data, n);
        free(data);
        if (!ok)
            fprintf(stderr, "[NV2A-VK] cannot save %s\n", nv2a_vk_pipeline_cache_path());
    }
    ReleaseSRWLockExclusive(&saving);
}

static void cache_flush_at_exit(const char *why)
{
    (void)why;
    nv2a_vk_pipeline_cache_flush();
}

/* ---- the queue ------------------------------------------------------------ */

#define CACHE_QUIET_MS 3000u            /* nothing compiled for so long: saved */
#define CACHE_BUSY_MS  15000u           /* and so often where that never comes: a first race
                                         * keeps the threads at work to its end */
#define COUNTED_FRAMES 3u               /* by then a draw's are: nv2a_vk.c's MAX_FRAMES */
#define COUNTED_MS     1000u            /* where no frames come */
#define LATELY         30u              /* frames */

/* All but so many of the logical processors, and one at least. */
static uint32_t threads_but(uint32_t spared)
{
    SYSTEM_INFO si;

    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > spared ? si.dwNumberOfProcessors - spared : 1;
}

/* While the title runs, as Dolphin's "Automatic". */
static uint32_t threads_behind(void)
{
    const char *e = getenv("RECOMP_NV2A_VK_COMPILE_THREADS");
    int n = e ? atoi(e) : 0;

    if (n <= 0) {
        uint32_t but = threads_but(3);

        return but > 4 ? 4 : but;
    }
    return n > 64 ? 64 : (uint32_t)n;
}

/* Before it starts. */
static uint32_t threads_before(void) { return threads_but(2); }

/* From here to make(): with the lock. */
static void unqueue(Nv2aVkPipeline *p)
{
    Nv2aVkPipeline **at = &s.first[p->priority], *before = NULL;

    while (*at != p) {
        before = *at;
        at = &before->after;
    }
    *at = p->after;
    if (s.last[p->priority] == p)
        s.last[p->priority] = before;
    p->after = NULL;
}

/* Those the frames drew for lately, the most pixels first; then the others in order, once
 * they had the time to be counted. */
static Nv2aVkPipeline *most_pixels(Nv2aVkPipeline *p)
{
    Nv2aVkPipeline *best = NULL, *other = NULL;

    for (; p; p = p->after)
        if (p->seen && s.frame - p->seen < LATELY) {
            if (!best || p->pixels > best->pixels)
                best = p;
        } else if (!other && (s.frame - p->since_frame >= COUNTED_FRAMES
                              || GetTickCount64() - p->since >= COUNTED_MS)) {
            other = p;
        }
    return best ? best : other;
}

static uint64_t program_of(uint64_t k);

/* The first whose program no thread is compiling: after that it takes 10 ms, beside it
 * as long as the other. */
static Nv2aVkPipeline *first_apart(Nv2aVkPipeline *p)
{
    uint64_t making[65];                /* the most threads, and the executor's */
    uint32_t i, n = 0;

    for (i = 0; s.busy && i < PIPELINES && n < 65; i++)
        if (s_pipes[i].hash && !s_pipes[i].own && s_pipes[i].state == MAKING)
            making[n++] = program_of(s_pipes[i].key);
    for (; p; p = p->after) {
        for (i = 0; i < n && making[i] != program_of(p->key); i++)
            ;
        if (i == n)
            break;
    }
    return p;
}

/* The next to compile, or NULL; *soon: there will be one shortly. */
static Nv2aVkPipeline *take(int *soon)
{
    int i;

    *soon = 0;
    for (i = 0; i < PRIORITIES; i++) {
        Nv2aVkPipeline *p = s.first[i];

        if (p && i == FOR_A_DRAW && s.by_pixels) {
            p = most_pixels(p);
            *soon = !p;
        } else if (p && i == GENERAL) {
            p = first_apart(p);
            *soon = !p;
        }
        if (p) {
            unqueue(p);
            return p;
        }
    }
    return NULL;
}

/* On this thread, without the lock while it compiles. */
static void make(Nv2aVkPipeline *p)
{
    VkPipeline made;

    InterlockedExchange(&p->state, MAKING);
    s.busy++;
    LeaveCriticalSection(&s.lock);
    made = p->own ? pipeline_part(p->key, p->words, PART_ALL)
                  : pipeline_general(p->key);
    EnterCriticalSection(&s.lock);
    p->pipeline = made;
    InterlockedExchange(&p->state, made ? READY : FAILED);
    s.busy--;
    InterlockedExchange(&s.unsaved, 1);
    if (p->own) {
        InterlockedDecrement(&s.own_due);
        InterlockedIncrement(&s.own_made);
    } else if (p->batch == s.batch) {
        InterlockedIncrement(&s.batch_done);
    }
    WakeAllConditionVariable(&s.made);
}

/* `number` from 0: how many may compile changes. The first saves the cache. */
static DWORD WINAPI compiler(LPVOID number)
{
    LONG mine = (LONG)(intptr_t)number;
    ULONGLONG saved = GetTickCount64();

    EnterCriticalSection(&s.lock);
    for (;;) {
        int soon = 0;
        Nv2aVkPipeline *p = mine < s.allowed ? take(&soon) : NULL;

        if (p) {
            make(p);
            if (!mine && GetTickCount64() - saved >= CACHE_BUSY_MS) {
                LeaveCriticalSection(&s.lock);
                nv2a_vk_pipeline_cache_flush();
                EnterCriticalSection(&s.lock);
                saved = GetTickCount64();
            }
            continue;
        }
        if (!SleepConditionVariableCS(&s.work, &s.lock, soon ? 10 : mine ? INFINITE : CACHE_QUIET_MS)
            && !mine && !soon && s.unsaved && !s.busy) {
            LeaveCriticalSection(&s.lock);
            nv2a_vk_pipeline_cache_flush();
            EnterCriticalSection(&s.lock);
        }
    }
}

/* 0: there are none. */
static int threads_start(void)
{
    static int tried, said;
    const char *e;
    uint32_t i, n;

    if (tried)                          /* at every pipeline asked for */
        return s.threads != 0;
    tried = 1;
    e = getenv("RECOMP_NV2A_VK_COMPILE_PRIORITY");
    n = threads_before();
    if (n < threads_behind())
        n = threads_behind();
    for (i = 0; i < n; i++) {
        HANDLE th = CreateThread(NULL, 0, compiler, (LPVOID)(intptr_t)i, 0, NULL);

        if (!th)
            break;
        if (!e || strcmp(e, "normal") != 0)     /* the title's threads go first */
            SetThreadPriority(th, e && strcmp(e, "lowest") == 0 ? THREAD_PRIORITY_LOWEST
                                                                : THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(th);
        s.threads++;
    }
    if (!s.threads)
        say_once(&said, "no thread to compile with", 0);
    return s.threads != 0;
}

static void threads_allow(uint32_t n)
{
    EnterCriticalSection(&s.lock);
    s.allowed = (LONG)n;
    WakeAllConditionVariable(&s.work);
    LeaveCriticalSection(&s.lock);
}

static int on_its_way(const Nv2aVkPipeline *p) { return p->state != READY && p->state != FAILED; }

/* Unless it is there or being compiled; sooner, if it was queued for later. */
static void queue(Nv2aVkPipeline *p, int priority)
{
    int threads = threads_start();

    if (p->own && !threads)
        return;                         /* the general one goes on drawing */
    EnterCriticalSection(&s.lock);
    if (priority == GENERAL && on_its_way(p) && p->batch != s.batch) {
        p->batch = s.batch;
        InterlockedIncrement(&s.batch_count);
    }
    if (p->state == IDLE || (p->state == QUEUED && priority < p->priority)) {
        if (p->state == QUEUED) {
            unqueue(p);
        } else {
            p->since = GetTickCount64();
            p->since_frame = s.frame;
            if (p->own)
                InterlockedIncrement(&s.own_due);
        }
        InterlockedExchange(&p->state, QUEUED);
        p->priority = priority;
        if (s.last[priority])
            s.last[priority]->after = p;
        else
            s.first[priority] = p;
        s.last[priority] = p;
        WakeAllConditionVariable(&s.work);
        if (!threads) {
            unqueue(p);
            make(p);
        }
    }
    LeaveCriticalSection(&s.lock);
}

/* Compiled here and now, or waited for where a thread is at it. */
static void need(Nv2aVkPipeline *p)
{
    EnterCriticalSection(&s.lock);
    if (p->state == IDLE || p->state == QUEUED) {
        if (p->state == QUEUED)
            unqueue(p);
        else if (p->own)
            InterlockedIncrement(&s.own_due);
        make(p);
    }
    while (p->state == MAKING)
        SleepConditionVariableCS(&s.made, &s.lock, INFINITE);
    LeaveCriticalSection(&s.lock);
}

/* ---- the table ------------------------------------------------------------ */

/* The state's own, with its words, or the general one (NULL). IDLE if it is new; NULL:
 * no room. */
static Nv2aVkPipeline *find(uint64_t key, const uint32_t *words)
{
    static int said;
    uint64_t hash;
    uint32_t i, n;

    key &= ~KEYS_AT_A_DRAW;
    hash = key * 0x9E3779B97F4A7C15ull;
    hash ^= hash >> 29;
    for (i = 0; words && i < KEY_WORDS; i++) {
        hash = (hash ^ words[i]) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 29;
    }
    hash |= 1;
    i = (uint32_t)(hash >> 40) % PIPELINES;
    for (n = 0; n < PIPELINES; n++, i = (i + 1) % PIPELINES) {
        Nv2aVkPipeline *p = &s_pipes[i];

        if (!p->hash) {
            if (words && s_owns == OWN_MOST)
                break;
            p->own = words != NULL;
            s_owns += words != NULL;
            p->key = key;
            if (words)
                memcpy(p->words, words, sizeof p->words);
            p->hash = hash;
            return p;
        }
        if (p->hash == hash && p->key == key && p->own == (words != NULL)
            && (!words || !memcmp(p->words, words, sizeof p->words)))
            return p;
    }
    say_once(&said, "too many pipelines", PIPELINES);
    return NULL;
}

static Nv2aVkPipeline *find_own(uint64_t key, const GpuDraw *d, uint32_t program)
{
    uint32_t w[KEY_WORDS];

    state_words(d, w);
    w[OWN_WORDS] = key & KEY_PROGRAM && !(key & KEY_FIXED) ? program : 0;
    return find(key, w);
}

/* ---- drawing -------------------------------------------------------------- */

/* What of a key decides how long a driver takes: the shaders and, where the fragment's
 * is not shared (shared_part), a surface of one or two channels and whether a depth it
 * sets is kept. An RX 480 that knows those takes 10 ms for the rest. */
static uint64_t program_of(uint64_t k)
{
    uint64_t of = KEY_PROGRAM | KEY_FIXED | KEY_RECIPROCAL | KEY_EXACT | KEY_TWO_SIDED
                | KEY_DEPTH_REPLACE | KEY_CUTOUT | KEY_EACH | 3ull << KEY_SAMPLES;

    if (!s_card.has_parts) {
        of |= k & KEY_DEPTH_REPLACE ? KEY_ZETA : 0;
        if ((k >> KEY_CLASS & 7) == C_8 || (k >> KEY_CLASS & 7) == C_88)
            of |= 7ull << KEY_CLASS;
    }
    return k & of;
}

/* The title waited for this one, though they are compiled ahead. */
#define WAITED_MS 10.0                  /* and more is said */
static void waited(const Nv2aVkPipeline *p, double ms)
{
    uint64_t of = program_of(p->key);
    int like = 0, shaders = 0;
    uint32_t i;

    for (i = 0; i < PIPELINES; i++)
        if (s_pipes[i].hash && !s_pipes[i].own && &s_pipes[i] != p && s_pipes[i].state == READY) {
            uint64_t other = program_of(s_pipes[i].key);

            like |= other == of;
            shaders |= ((other ^ of) & ~(7ull << KEY_CLASS)) == 0;
        }
    s_card.stats->waits++;
    if (!shaders)
        s_card.stats->waits_unlike++;
    if (!like || ms >= WAITED_MS)
        fprintf(stderr, "[NV2A-VK] the title waited %.0f ms for general pipeline %012llX%s\n",
                ms, (unsigned long long)p->key, like ? "" : ", and none like it was ahead");
}

static VkPipeline at_once(Nv2aVkPipeline *p)
{
    static int said;

    if (on_its_way(p)) {
        int phase = nv2a_perf_phase(NV2A_PERF_PIPELINES);
        double from = now_ms();

        need(p);
        if (s_ahead && !p->own)
            waited(p, now_ms() - from);
        nv2a_perf_phase(phase);
    }
    if (p->state == FAILED)
        say_once(&said, "cannot make a pipeline", (uint32_t)p->key);
    return p->pipeline;
}

/* With RECOMP_NV2A_VK_STATS, once for each key: what the list should have. */
static void drawn_with(uint64_t k)
{
    Nv2aVkPipeline *p = s_card.log_slow ? find(k, NULL) : NULL;

    if (p && !p->drawn)
        fprintf(stderr, "[NV2A-VK] drawn with: %012llX%s\n", (unsigned long long)p->key,
                p->batch ? "" : ", not on the list");
    if (p)
        p->drawn = 1;
}

VkPipeline nv2a_vk_pipeline_for(uint64_t k, const GpuDraw *d, uint32_t program,
                                Nv2aVkPipeline **instead)
{
    /* The last draw's, while the key and state are the same: most draws repeat
     * it. Not one it fell back to while its own was compiling. */
    static struct { uint64_t k; LONG how; GpuDraw d; uint32_t program; VkPipeline p; int own; } last;
    Nv2aVkPipeline *own, *general;
    LONG how = s_how;

    *instead = NULL;
    if (last.p && last.k == k && last.how == how && last.program == program
        && memcmp(&last.d, d, sizeof *d) == 0) {
        if (last.own)
            s_card.stats->specialized_draws++;
        return last.p;
    }
    drawn_with(k);
    last.k = k;
    last.how = how;
    last.program = program;
    last.d = *d;
    own = how ? find_own(k, d, program) : NULL;
    if (own && how == NV2A_VK_COMPILE_SYNC)
        at_once(own);
    else if (own && on_its_way(own))
        queue(own, FOR_A_DRAW);
    last.own = own && own->state == READY;
    if (last.own) {
        s_card.stats->specialized_draws++;
        last.p = own->pipeline;
        return last.p;
    }
    if (own && on_its_way(own))
        *instead = own;
    general = find(k, NULL);
    last.p = general ? at_once(general) : VK_NULL_HANDLE;
    if (how) {                          /* its own may be there at the next */
        VkPipeline p = last.p;

        last.p = VK_NULL_HANDLE;
        return p;
    }
    return last.p;
}

int nv2a_vk_pipelines_by_pixels(void)
{
    const char *e = getenv("RECOMP_NV2A_VK_COMPILE_ORDER");

    return !e || strcmp(e, "arrival") != 0;
}

void nv2a_vk_pipelines_shaded(Nv2aVkPipeline *const *instead, const uint64_t *pixels, uint32_t n)
{
    uint32_t i;

    EnterCriticalSection(&s.lock);
    if (!++s.frame)
        s.frame = 1;
    for (i = 0; i < n; i++) {
        Nv2aVkPipeline *p = instead[i];

        if (p->seen != s.frame)
            p->pixels = 0;
        p->seen = s.frame;
        p->pixels += pixels[i];
    }
    LeaveCriticalSection(&s.lock);
}

/* ---- the general ones, compiled ahead ------------------------------------- */

/* What takes long is one of a few programs whatever the title (program_of). One
 * pipeline of each that the quality can draw with, before the title starts, leaves the
 * driver's cache the long part of all the others. */
static void ahead(uint64_t k)
{
    Nv2aVkPipeline *p = find(k, NULL);

    if (p && on_its_way(p))
        queue(p, GENERAL);
}

/* Every program output_key() and depth_key() can ask for with these vertices. */
static void ahead_fragments(uint64_t k, const Nv2aVkQuality *q)
{
    uint64_t many = k | (uint64_t)log2_of(q->samples) << KEY_SAMPLES;
    uint64_t each = q->each && s_card.sh.each_frag ? KEY_EACH : 0;

    ahead(k);
    ahead(k | KEY_DEPTH_REPLACE);
    if (q->samples == 1)
        return;
    ahead(many | each);
    ahead(many | each | KEY_DEPTH_REPLACE);
    if (q->alpha == NV2A_VK_ALPHA_TEST_AA_PIXEL)
        ahead(many);
    else if (q->alpha == NV2A_VK_ALPHA_TEST_AA_SAMPLE && s_card.sh.each_frag)
        ahead(many | KEY_EACH);
    else if (!each)
        ahead(many | KEY_CUTOUT);
}

/* The rest is for cards that compile every pipeline whole: what ten titles drew with in
 * play (2026-12-16). Once its program is there each takes an RX 480 10 ms, but a scene that
 * starts asks for many in one frame. What a title lacks, RECOMP_NV2A_VK_STATS says
 * (drawn_with()). */

/* Over the scene: lines, smooth ones too, points, and only depth. */
static void ahead_scene(uint64_t k)
{
    const uint64_t lines = (uint64_t)TOPO_LINES << KEY_TOPO;

    ahead(k | lines);
    ahead(k | lines | KEY_SMOOTH);
    ahead(k | (uint64_t)TOPO_POINTS << KEY_TOPO);
    ahead(k | KEY_NOTHING);
}

/* Into surfaces of one and two channels. */
static void ahead_small(uint64_t k)
{
    k &= ~(7ull << KEY_CLASS);
    ahead(k | (uint64_t)C_8 << KEY_CLASS);
    ahead(k | (uint64_t)C_88 << KEY_CLASS);
}

/* Into pictures, with no depth buffer. */
static void ahead_pictures(uint64_t k)
{
    k &= ~(KEY_ZETA | 7ull << KEY_CLASS);
    ahead(k);
    if (k & KEY_FIXED)
        return;
    ahead(k | (uint64_t)C_565 << KEY_CLASS);
    ahead(k | (uint64_t)C_1555 << KEY_CLASS);
}

/* What a quality draws with. */
static void quality_list(const Nv2aVkQuality *q)
{
    const uint64_t any = 1 | KEY_ZETA;  /* and C_8888, which is 0 */
    const uint64_t many = (uint64_t)log2_of(q->samples) << KEY_SAMPLES;
    const uint64_t each = many && q->each && s_card.sh.each_frag ? KEY_EACH : 0;
    const uint64_t depths[3] = { 0, KEY_RECIPROCAL, KEY_EXACT };
    uint32_t fixed, depth, topo;

    for (fixed = 0; fixed < 2; fixed++) {
        uint64_t k = any | KEY_PROGRAM | (fixed ? KEY_FIXED : 0);

        for (depth = 0; depth < (q->exact && s_card.has_exact_depth ? 3u : 2u); depth++) {
            ahead_fragments(k | depths[depth], q);
            ahead_fragments(k | depths[depth] | KEY_TWO_SIDED, q);
            if (s_card.has_parts || depths[depth] == KEY_RECIPROCAL)
                continue;
            ahead_small(k | depths[depth]);
            ahead_scene(k | depths[depth] | many | each);
            if (many) {                 /* its surfaces of one sample */
                ahead_small(k | depths[depth] | many | each);
                ahead_scene(k | depths[depth]);
            }
            if (!fixed)                 /* a scene of 16 bits, as Fable's */
                ahead_fragments(k | depths[depth] | (uint64_t)C_1555 << KEY_CLASS, q);
        }
        if (!s_card.has_parts)
            ahead_pictures(k);
        for (topo = TOPO_LINES; topo <= TOPO_POINTS; topo++)
            ahead(k | (uint64_t)topo << KEY_TOPO);
    }
    ahead(any);                         /* clear()'s */
    ahead(any | many);
}

static int preparing(void) { return s.batch_done < s.batch_count; }

/* A new batch. What no draw waits for is not compiled after all. */
static void batch_drop(void)
{
    static const int later[2] = { GENERAL, FOR_NEXT };
    int i;

    EnterCriticalSection(&s.lock);
    for (i = 0; i < 2; i++)
        while (s.first[later[i]]) {
            Nv2aVkPipeline *p = s.first[later[i]];

            unqueue(p);
            InterlockedExchange(&p->state, IDLE);
            if (p->own)
                InterlockedDecrement(&s.own_due);
        }
    s.batch++;
    s.batch_count = s.batch_done = 0;
    LeaveCriticalSection(&s.lock);
}

#define WORTH_SAVING_MS 1000u           /* not where all were in the cache */

int nv2a_vk_pipelines_ahead(const Nv2aVkQuality *q)
{
    const char *e = getenv("RECOMP_NV2A_VK_PREPARE");
    ULONGLONG from = GetTickCount64(), took;
    int all;

    if ((e && strcmp(e, "0") == 0) || s_how == NV2A_VK_COMPILE_SYNC)
        return 0;
    s_ahead = 1;
    batch_drop();
    threads_allow(threads_before());
    quality_list(q);
    all = nv2a_vk_progress(&s.batch_done, s.batch_count, s_card.props->deviceName);
    threads_allow(threads_behind());
    took = GetTickCount64() - from;
    fprintf(stderr, "[NV2A-VK] %ld of %ld general pipelines ready before the start, %llu ms%s\n",
            (long)s.batch_done, (long)s.batch_count, (unsigned long long)took,
            all ? "" : ": the window was closed, ending");
    if (!all) {                         /* a part of them saved: an RX 480 was no faster */
        fflush(stdout);
        fflush(stderr);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    if (took >= WORTH_SAVING_MS)
        nv2a_vk_pipeline_cache_flush();
    return 1;
}

/* ---- another quality ------------------------------------------------------- */

static struct {
    int on;
    int listed;                         /* its general pipelines are there */
    Nv2aVkQuality q;
    uint32_t due;                       /* what this frame's draws lack */
    uint32_t quiet;                     /* frames that lacked nothing */
    double since;
} s_next;

int nv2a_vk_quality_same(const Nv2aVkQuality *a, const Nv2aVkQuality *b)
{
    return a->samples == b->samples && a->each == b->each && a->alpha == b->alpha
        && a->exact == b->exact;
}

const Nv2aVkQuality *nv2a_vk_quality_next(void)
{
    return s_next.on && s_next.listed ? &s_next.q : NULL;
}

void nv2a_vk_quality_look(uint64_t key, const GpuDraw *d, uint32_t program)
{
    Nv2aVkPipeline *p = s_how ? find_own(key, d, program) : NULL;

    if (p && on_its_way(p) && threads_start()) {
        queue(p, FOR_NEXT);
        s_next.due++;
    }
    p = find(key, NULL);
    if (p && on_its_way(p)) {
        queue(p, GENERAL);
        s_next.due++;
    }
}

/* A scene can draw something only every few frames; and one that goes on changing
 * must not put the change off for good: the general pipelines are there. */
#define NEXT_QUIET 15u                  /* frames */
#define NEXT_MOST_MS 30000.0

void nv2a_vk_quality_follow(const Nv2aVkQuality *want, Nv2aVkQuality *drawn)
{
    int late;

    if (nv2a_vk_quality_same(want, drawn)) {
        if (s_next.on)
            batch_drop();
        s_next.on = 0;
        return;
    }
    if (!s_next.on || !nv2a_vk_quality_same(want, &s_next.q)) {
        batch_drop();
        memset(&s_next, 0, sizeof s_next);
        s_next.on = 1;
        s_next.q = *want;
        quality_list(want);
        return;
    }
    if (!s_next.listed) {
        s_next.listed = !preparing();
        s_next.since = now_ms();
        return;
    }
    late = now_ms() - s_next.since > NEXT_MOST_MS;
    s_next.quiet = s_next.due ? 0 : s_next.quiet + 1;
    s_next.due = 0;
    if (s_next.quiet < NEXT_QUIET && !late)
        return;
    *drawn = *want;
    s_next.on = 0;
    fprintf(stderr, "[NV2A-VK] %u samples%s%s from here on: shaders compiled%s\n",
            want->samples, want->each ? ", each shaded" : "",
            want->exact ? ", exact depth" : "", late ? ", but for some of the scene's" : "");
}

/* ---- for others ------------------------------------------------------------- */

void nv2a_vk_pipelines_start(const Nv2aVkPipelinesCard *card)
{
    s_card = *card;
    InitializeCriticalSection(&s.lock);
    InitializeConditionVariable(&s.work);
    InitializeConditionVariable(&s.made);
    s.by_pixels = card->counts_pixels && nv2a_vk_pipelines_by_pixels();
    s.allowed = (LONG)threads_behind();
    s.batch = 1;
    cache_open();
    recomp_exit_hook_add(cache_flush_at_exit);
}

VkPipelineCache nv2a_vk_pipelines_cache(void) { return s_cache; }

void nv2a_vk_pipelines_stats(unsigned *made, unsigned *due)
{
    *made = (unsigned)s.own_made;
    *due = (unsigned)s.own_due;
}

int nv2a_vk_preparing(int *done, int *count)
{
    *done = (int)s.batch_done;
    *count = (int)s.batch_count;
    return *done < *count;
}

int nv2a_vk_compiling(int *done, int *count)
{
    if (!s_ahead)
        return 0;
    if (nv2a_vk_preparing(done, count))
        return 1;
    *done = *count = 0;
    return s.own_due != 0;
}

void nv2a_vk_shader_compile(Nv2aVkShaderCompile how)
{
    if ((int)how >= 0 && how < NV2A_VK_COMPILE_MODES)
        InterlockedExchange(&s_how, how);
}

void nv2a_vk_shader_compile_named(const char *e)
{
    static const char *const names[NV2A_VK_COMPILE_MODES] = { "off", "async", "sync" };
    int i;

    for (i = 0; i < NV2A_VK_COMPILE_MODES; i++)
        if (strcmp(e, names[i]) == 0) {
            nv2a_vk_shader_compile((Nv2aVkShaderCompile)i);
            return;
        }
    fprintf(stderr, "[NV2A-VK] no shader compile %s: off, async or sync\n", e);
}
