/*
 * nv2a_vk.c -- a Vulkan 1.3 renderer for the pushbuffer executor.
 *
 * The same job as nv2a_gl.c, on Vulkan: registered as the executor's back end
 * (nv2a_backend.h, draw_raw), it turns the method shadow into draws. Built
 * instead of nv2a_gl for the Switch's NVK (mesa-switch, linked statically)
 * and, on Linux, any Vulkan driver (lavapipe runs it headless).
 *
 *   surfaces   one image per colour-surface address (B8G8R8A8, rows top-first
 *              like guest memory), depth per zeta address (as nv2a_gl). All
 *              images live in VK_IMAGE_LAYOUT_GENERAL: a surface is drawn
 *              into, sampled and blitted without layout changes, ordered by
 *              memory barriers between rendering passes.
 *   textures   the GL renderer's cache and decoders; uploaded through the
 *              frame's staging ring. DXT stays compressed (BC1/2/3).
 *   shaders    gl_vsh.c / gl_psh.c in their Vulkan dialect, compiled to
 *              SPIR-V at run time by glslang, cached by what generated them.
 *   pipelines  keyed by the shader pair, blend state, colour mask, whether
 *              there is a depth buffer and the topology class; everything
 *              else (depth, stencil, cull, winding, topology, vertex layout,
 *              viewport) is dynamic state.
 *   uniforms   two std140 blocks per draw in the frame ring, textures as
 *              combined image samplers, all through push descriptors.
 *
 * Two frames in flight. Everything runs on the executor's thread.
 *
 * Runtime switches (the GL renderer's names where they mean the same):
 *   RECOMP_GL_DUMP=<prefix>[,every]  write presented frames as BMP
 *   RECOMP_GL_TRACE=1                shader sources on compile errors
 *   RECOMP_GL_SCALE=<k>              render surfaces at k times the title's
 *                                    resolution, fractions allowed (1.5;
 *                                    0.5..4, default 1)
 *   RECOMP_GL_SCALE_X=<k>            horizontal scale, if not the same
 *   RECOMP_VK_SQUARE=0               widescreen without 4/3 more columns on
 *                                    surfaces without horizontal AA
 *   RECOMP_VK_MIPS=0                 sample level 0 only (no mip chains)
 *   RECOMP_VK_ANISO=<n>              anisotropic filtering of mipmapped
 *                                    textures (default 16; 1 = off)
 *   RECOMP_VK_LOD_BIAS=<b>           mip bias of mipmapped textures
 *                                    (default -0.25: a little sharper)
 *   RECOMP_VK_FXAA=0                 present with a plain blit, no FXAA
 *   RECOMP_VK_VALIDATION=1           (Linux) enable the Khronos validation layer
 *   RECOMP_VK_HEADLESS=1             (Linux) no window, no present
 *   RECOMP_PRESENT_FILL=1            fill the screen's height, sides cut (16:9
 *                                    on 16:10; never past 4:3)
 *   RECOMP_VK_DCC=1                  (Linux) keep AMD colour compression
 *                                    (default: RADV_DEBUG=nodcc, issue #45)
 */
#include "nv2a_vk.h"
#include "../nv2a_gl/gl_psh.h"
#include "../nv2a_gl/gl_vsh.h"
#include "../kernel/nv2a_backend.h"

#if defined(__SWITCH__)
#include <switch.h>
#define VK_USE_PLATFORM_VI_NN 1
#endif
#include <vulkan/vulkan.h>
#if !defined(__SWITCH__)
#include <SDL.h>
#include <SDL_vulkan.h>
#endif
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern ptrdiff_t xbox_GetMemoryOffset(void);

#define LOGE(...) fprintf(stderr, "  [VK] " __VA_ARGS__)

static int s_state;            /* 0 untried, 1 ready, -1 failed */
static int s_trace;
/* RECOMP_VK_TRACE=<n>: name every step of the first n draws, clears and
 * flips (a crash inside the driver then ends the log at the step). */
static int s_vtrace;
#define VT(...) do { if (s_vtrace > 0) { fprintf(stderr, "  [VKT] " __VA_ARGS__); fflush(stderr); } } while (0)
static uint32_t s_frame;
/* RECOMP_TEX_CHANGES=1: log every cached texture whose guest bytes changed
 * (re-uploaded). Finds textures a title frees while still drawing them. */
static int s_tex_changes = -1;
static int s_drew_any;
static int fxaa_on(void);
static int fsr_on(void);
static const uint32_t *s_regs;
static const Nv2aRawBatch *s_batch;

/* Hitch accounting, as in nv2a_gl. */
static uint32_t s_hz_progs, s_hz_texs, s_hz_draws;
static uint64_t s_hz_prog_ns, s_hz_tex_ns, s_hz_tex_bytes;
static uint64_t hz_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ── Device ───────────────────────────────────────────────────────── */

static VkInstance       s_inst;
static VkPhysicalDevice s_pd;
static VkDevice         s_dev;
static VkQueue          s_queue;
static uint32_t         s_qfam;
static VkPhysicalDeviceMemoryProperties s_memprops;
static VkDeviceSize     s_ubo_align = 256;
static uint32_t         s_ubo_range = 16384;
static VkFormat         s_depth_fmt = VK_FORMAT_D24_UNORM_S8_UINT;
static int              s_have_bc, s_have_depth_clamp;

static PFN_vkCmdPushDescriptorSetKHR  p_push_desc;
static PFN_vkCmdSetVertexInputEXT     p_vertex_input;
static PFN_vkCmdBeginRendering        p_begin_rendering;
static PFN_vkCmdEndRendering          p_end_rendering;
static PFN_vkCmdSetCullMode           p_cull_mode;
static PFN_vkCmdSetFrontFace          p_front_face;
static PFN_vkCmdSetPrimitiveTopology  p_topology;
static PFN_vkCmdSetDepthTestEnable    p_depth_test;
static PFN_vkCmdSetDepthWriteEnable   p_depth_write;
static PFN_vkCmdSetDepthCompareOp     p_depth_op;
static PFN_vkCmdSetStencilTestEnable  p_stencil_test;
static PFN_vkCmdSetStencilOp          p_stencil_op;

/* Presentation. */
static VkSurfaceKHR   s_surface;
static VkSwapchainKHR s_swapchain;
static VkFormat       s_sc_format;
static VkExtent2D     s_sc_extent;
static uint32_t       s_sc_count;
static VkImage        s_sc_images[8];
static VkImageView    s_sc_views[8];
/* Signalled by the frame's submit, waited on by the present of the same
 * image. Per image, not per frame: a frame's fence does not cover the
 * presentation wait, so a per-frame semaphore could be re-signalled while
 * the previous present still waits on it. */
static VkSemaphore    s_sc_rendered[8];
static int            s_headless;
#if !defined(__SWITCH__)
static SDL_Window    *s_win;
static int            s_sc_resize;  /* window size changed: new swapchain */
#endif

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < s_memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (s_memprops.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static VkDeviceMemory alloc_mem(VkMemoryRequirements rq, VkMemoryPropertyFlags want)
{
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkDeviceMemory m = VK_NULL_HANDLE;
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, want);
    if (ai.memoryTypeIndex == UINT32_MAX && (want & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
        ai.memoryTypeIndex = mem_type(rq.memoryTypeBits, want & ~VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX)
        return VK_NULL_HANDLE;
    if (vkAllocateMemory(s_dev, &ai, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

/* ── Frames in flight ─────────────────────────────────────────────── */

#define VK_FRAMES 2
#define RING_BYTES (48u << 20)

typedef struct {
    VkImage image; VkImageView view; VkDeviceMemory mem; VkPipeline pipe;
} Garbage;

typedef struct {
    VkCommandPool   pool;
    VkCommandBuffer cb;
    VkFence         fence;
    VkSemaphore     acquired;
    VkBuffer        ring;
    VkDeviceMemory  ring_mem;
    uint8_t        *ring_ptr;
    VkDeviceSize    ring_off;
    int             submitted;
    Garbage        *garbage;
    uint32_t        ngarbage, garbage_cap;
} Frame;

static Frame  s_fr[VK_FRAMES];
static Frame *s_f;             /* the frame being recorded */
static uint32_t s_fi;
static VkCommandBuffer s_cb;   /* s_f->cb while recording */
static uint32_t s_cb_gen;      /* bumped at every vkBeginCommandBuffer */
static int s_dyn_valid;
static int s_transfer_pending; /* see pass_barrier */

static void garbage_add_pipe(VkPipeline pipe);
static void garbage_add(VkImage img, VkImageView view, VkDeviceMemory mem)
{
    Frame *f = s_f;
    if (f->ngarbage == f->garbage_cap) {
        f->garbage_cap = f->garbage_cap ? f->garbage_cap * 2 : 64;
        f->garbage = (Garbage *)realloc(f->garbage, f->garbage_cap * sizeof *f->garbage);
    }
    f->garbage[f->ngarbage].image = img;
    f->garbage[f->ngarbage].view = view;
    f->garbage[f->ngarbage].mem = mem;
    f->garbage[f->ngarbage].pipe = VK_NULL_HANDLE;
    f->ngarbage++;
}

static void garbage_add_pipe(VkPipeline pipe)
{
    garbage_add(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    s_f->garbage[s_f->ngarbage - 1].pipe = pipe;
}

static void garbage_free(Frame *f)
{
    uint32_t i;
    for (i = 0; i < f->ngarbage; i++) {
        if (f->garbage[i].view) vkDestroyImageView(s_dev, f->garbage[i].view, NULL);
        if (f->garbage[i].image) vkDestroyImage(s_dev, f->garbage[i].image, NULL);
        if (f->garbage[i].mem) vkFreeMemory(s_dev, f->garbage[i].mem, NULL);
        if (f->garbage[i].pipe) vkDestroyPipeline(s_dev, f->garbage[i].pipe, NULL);
    }
    f->ngarbage = 0;
}

static void frame_begin(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    s_f = &s_fr[s_fi];
    if (s_f->submitted) {
        vkWaitForFences(s_dev, 1, &s_f->fence, VK_TRUE, UINT64_MAX);
        vkResetFences(s_dev, 1, &s_f->fence);
        s_f->submitted = 0;
    }
    garbage_free(s_f);
    s_f->ring_off = 0;
    vkResetCommandPool(s_dev, s_f->pool, 0);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_f->cb, &bi);
    s_cb = s_f->cb;
    s_cb_gen++;
    s_dyn_valid = 0;
    s_transfer_pending = 1;
}

/* Space in this frame's ring: returns the offset, *ptr the mapping. */
static void flush_frame_wait(void);
static VkDeviceSize ring_alloc(VkDeviceSize size, VkDeviceSize align, void **ptr)
{
    VkDeviceSize at = (s_f->ring_off + align - 1) & ~(align - 1);
    if (at + size > RING_BYTES) {
        /* A frame larger than the ring: finish what is recorded, wait for
         * it, and start over in the same ring. Slow, but only in extremes. */
        static int warned;
        if (!warned++)
            LOGE("frame ring (%u MB) full: flushing mid-frame\n", RING_BYTES >> 20);
        flush_frame_wait();
        at = 0;
        if (size > RING_BYTES) {
            *ptr = NULL;
            return 0;
        }
    }
    s_f->ring_off = at + size;
    *ptr = s_f->ring_ptr + at;
    return at;
}

/* ── Rendering passes and barriers ────────────────────────────────── */

/* w, h are the surface in the title's pixels (anti-aliasing included) --
 * what the shaders, clip rectangles and texture lookups work in. pw, ph are
 * the image: w, h times the render scale. */
typedef struct {
    uint32_t va, w, h, pw, ph;
    VkImage image; VkImageView view; VkDeviceMemory mem;
    uint32_t used;
    uint32_t aa_sx, aa_sy;
    int dirty;                 /* written since the last barrier */
    int sampled;               /* read by a draw since the last barrier */
    uint32_t gen;              /* bumped by every draw and clear into it */
    VkFormat fmt;              /* image format; 0 = B8G8R8A8_UNORM */
} VkSurf;

/* Render targets (RECOMP_VK_HIGH_PRECISION=1, the Steam Deck default): the
 * title's surfaces are 8 bits a channel, and its multi-pass effects -- the
 * glow blurs and accumulation, fog, the colour-grade lookups -- band in
 * smooth gradients (sky, fog, light halos). They are kept as 16-bit UNORM
 * instead when the device can blend, filter and blit it: the same 0..1
 * clamping as the console's 8-bit targets (additive passes saturate the
 * same way, unlike a float format), 256x finer steps, and the present pass
 * dithers once into the 8-bit swapchain. Twice the render-target memory
 * and bandwidth. */
static VkFormat s_surf_fmt = VK_FORMAT_B8G8R8A8_UNORM;

static int hiprec_wanted(void)
{
    /* Off unless asked for (the Steam Deck build sets it at boot). */
    const char *e = getenv("RECOMP_VK_HIGH_PRECISION");
    return e && *e == '1';
}

typedef struct {
    uint32_t va, pw, ph;
    VkImage image; VkImageView view; VkDeviceMemory mem;
    uint32_t used;
    int dirty;                 /* used as an attachment since the last barrier */
    VkImageView zview;         /* depth aspect only, for sampling (neon light) */
} VkDepthBuf;

/* Neon underglow as a light (RECOMP_VK_NEON_LIGHT=1, the Steam Deck
 * default; see neon_light below). */
static int neon_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_VK_NEON_LIGHT");
        on = e && *e == '1';
    }
    return on;
}

/* Soft light volumes (RECOMP_VK_SOFT_VOLUMES=1, the Steam Deck default;
 * see soft_draw below). */
static int soft_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_VK_SOFT_VOLUMES");
        on = e && *e == '1';
    }
    return on;
}

#define VK_MAX_SURF 32
#define VK_MAX_DEPTH 16

/* RECOMP_GL_SCALE, as in nv2a_gl: only the pixels behind a surface grow, so
 * the viewport, clear rectangles, read-backs and the present blit scale and
 * nothing else does. Capped per surface by the device's image limits.
 * Horizontal: s_scale times s_xratio, 1 unless RECOMP_GL_SCALE_X sets the
 * horizontal scale outright (a game option's rescale keeps the ratio).
 * s_square: widescreen shows the title's 640x480 at 16:9, so surfaces
 * narrower than 1280 get 4/3 more columns -- square pixels (races: 1.5x
 * -> 1280x720), and surfaces 1280 or wider (the front end's 1280x480, aa
 * 2x1) 2/3 of theirs: the same 16:9 picture, 1280x720 at 1.5x, not
 * 1920x720 (the title's horizontal supersampling is dropped).
 * Decided by the width alone, never the AA mode: surfaces that share a zeta
 * buffer must get the same stored size, or depth_get hands the second one a
 * fresh, empty depth buffer. The garage draws the car into the 1280x480 aa
 * 2x1 back buffer and the neon into a 1280-wide target without AA on the
 * same Z; widened by AA mode, the neon showed through the car (issue #32).
 * RECOMP_VK_SQUARE=0 off; RECOMP_GL_SCALE_X overrides it. */
static double   s_scale = 1.0, s_scale_x = 1.0, s_xratio = 1.0;
static int      s_square, s_square_env;

/* Picture options set at run time (NFSU2: Options -> Video), read by the
 * renderer: FXAA on/off (at every present), FSR 1 upscaling on/off (at
 * every present that enlarges the picture), anisotropic level 1..16 (per
 * sampler key, capped by RECOMP_VK_ANISO and the device) and square pixels
 * on/off (at the next flip, like nv2a_vk_scale_pct). The env switches
 * (RECOMP_VK_FXAA=0, RECOMP_VK_FSR=0, RECOMP_VK_SQUARE=0, ...) still force
 * them off. */
volatile int nv2a_vk_fxaa = 1;
volatile int nv2a_vk_fsr = 1;
/* The screen aspect of a widescreen title's anamorphic 640x480 (the title
 * sets it at boot: NFSU2_ASPECT; 16:9 is what the Xbox's TVs showed).
 * Presenting and square pixels follow it. */
volatile float nv2a_vk_wide_aspect = 16.0f / 9.0f;
volatile int nv2a_vk_aniso = 16;
volatile int nv2a_vk_square = 1;
static uint32_t s_max_size = 4096;

/* Render scale asked for at run time, in percent (a game option: NFSU2's
 * Options -> Video); 0 = none, keep RECOMP_GL_SCALE. Applied at the next
 * flip (rescale_surfaces). */
volatile int nv2a_vk_scale_pct;

/* The stored size of a w x h surface at the current scale, capped per axis
 * by the device's image limits. */
static void stored_size(uint32_t w, uint32_t h, uint32_t *pw, uint32_t *ph)
{
    double sq = nv2a_vk_wide_aspect * 0.75;     /* 4/3 at 16:9 */
    double kx = s_scale_x * (s_square ? (w < 1280 ? sq : sq * 0.5) : 1.0), ky = s_scale;
    if (w * kx > (double)s_max_size)
        kx = (double)s_max_size / w;
    if (h * ky > (double)s_max_size)
        ky = (double)s_max_size / h;
    *pw = (uint32_t)(w * kx + 0.5); *ph = (uint32_t)(h * ky + 0.5);
    if (!*pw) *pw = 1;
    if (!*ph) *ph = 1;
}

/* v title pixels of a surface l wide, in the p stored pixels behind it. */
static uint32_t to_stored(uint32_t v, uint32_t p, uint32_t l)
{
    return (uint32_t)(((uint64_t)v * p + l / 2) / l);
}
static VkSurf     s_surf[VK_MAX_SURF];
static VkDepthBuf s_depth[VK_MAX_DEPTH];
static VkSurf    *s_last;

static int         s_in_render;
static VkSurf     *s_rt;
static VkDepthBuf *s_rt_depth;

/* Barriers. Every one drains the GPU on NVK, so a pass only gets one when
 * it depends on earlier work (RECOMP_VK_SYNC=0: before every pass, as it
 * used to be):
 *  - a copy, clear or blit since the last barrier (s_transfer_pending; also
 *    set at the start of every command buffer) -> barrier_all;
 *  - its colour surface or depth buffer was drawn into, or the surface was
 *    sampled, since the last barrier, or the draw samples a surface drawn
 *    into since then (s_read_pending) -> a barrier over the attachment and
 *    fragment stages;
 *  - otherwise (a surface not touched since the last barrier: the cube
 *    faces, reflection targets, ...) none.
 * Both kinds cover every image, so either one clears all the flags. */
static int s_read_pending;
static uint32_t s_st_bar_full, s_st_bar_gfx, s_st_bar_skip;

static void barrier_flags_clear(void)
{
    int i;
    for (i = 0; i < VK_MAX_SURF; i++)
        s_surf[i].dirty = s_surf[i].sampled = 0;
    for (i = 0; i < VK_MAX_DEPTH; i++)
        s_depth[i].dirty = 0;
    s_read_pending = 0;
}

static void barrier_all(void)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    barrier_flags_clear();
    s_transfer_pending = 0;
    s_st_bar_full++;
}

/* Attachment writes -> later attachment use and fragment shader reads;
 * fragment shader reads -> later attachment writes. */
static void barrier_gfx(void)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    VkPipelineStageFlags st = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    mb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(s_cb, st, st, 0, 1, &mb, 0, NULL, 0, NULL);
    barrier_flags_clear();
    s_st_bar_gfx++;
}

/* Before a pass on s (and d): the barrier it needs, if any. */
static void pass_barrier(VkSurf *s, VkDepthBuf *d)
{
    static int sync = -1;
    if (sync < 0) {
        const char *e = getenv("RECOMP_VK_SYNC");
        sync = !(e && *e == '0');
        fprintf(stderr, "  [VK] pass barriers: %s\n", sync ? "only where needed" : "every pass");
    }
    if (!sync || s_transfer_pending)
        barrier_all();
    else if (s_read_pending || s->dirty || s->sampled || (d && d->dirty))
        barrier_gfx();
    else
        s_st_bar_skip++;
}

static void end_rendering(void)
{
    if (s_in_render) {
        p_end_rendering(s_cb);
        s_in_render = 0;
    }
}

static VkRect2D s_sc_cur;               /* scissor set in this pass */

static void set_viewport(uint32_t pw, uint32_t ph)
{
    VkViewport vp = { 0, 0, (float)pw, (float)ph, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { pw, ph } };
    vkCmdSetViewport(s_cb, 0, 1, &vp);
    vkCmdSetScissor(s_cb, 0, 1, &sc);
    s_sc_cur = sc;
}

/* SET_SURFACE_CLIP as the scissor, in s's stored pixels. NFSU2's split
 * screen draws each player's world with the clip set to that player's
 * half; the vertex programs place it there but do not stop at the edge.
 * Same as nv2a_gl.c (and xemu). Call inside the pass (begin_rendering
 * resets it to the whole surface). */
static void set_surface_scissor(const uint32_t *r, const VkSurf *s)
{
    uint32_t x0 = (r[0x200 / 4] & 0xFFFF) * s->aa_sx, x1 = x0 + (r[0x200 / 4] >> 16) * s->aa_sx;
    uint32_t y0 = (r[0x204 / 4] & 0xFFFF) * s->aa_sy, y1 = y0 + (r[0x204 / 4] >> 16) * s->aa_sy;
    VkRect2D sc = { { 0, 0 }, { s->pw, s->ph } };

    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (x1 > x0 && y1 > y0) {
        sc.offset.x = (int32_t)to_stored(x0, s->pw, s->w);
        sc.offset.y = (int32_t)to_stored(y0, s->ph, s->h);
        sc.extent.width = to_stored(x1, s->pw, s->w) - (uint32_t)sc.offset.x;
        sc.extent.height = to_stored(y1, s->ph, s->h) - (uint32_t)sc.offset.y;
    }
    if (memcmp(&sc, &s_sc_cur, sizeof sc)) {
        vkCmdSetScissor(s_cb, 0, 1, &sc);
        s_sc_cur = sc;
    }
}

static void begin_rendering(VkSurf *s, VkDepthBuf *d)
{
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };

    if (s_in_render && s_rt == s && s_rt_depth == d)
        return;
    end_rendering();
    pass_barrier(s, d);
    ca.imageView = s->view;
    ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = s->pw;
    ri.renderArea.extent.height = s->ph;
    if (d) {
        if (d->pw < ri.renderArea.extent.width) ri.renderArea.extent.width = d->pw;
        if (d->ph < ri.renderArea.extent.height) ri.renderArea.extent.height = d->ph;
    }
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (d) {
        da.imageView = d->view;
        da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pDepthAttachment = &da;
        ri.pStencilAttachment = &da;
    }
    p_begin_rendering(s_cb, &ri);
    s_in_render = 1;
    s_rt = s;
    s_rt_depth = d;
    if (d)
        d->dirty = 1;
    set_viewport(s->pw, s->ph);
}

/* An image in GENERAL layout, from UNDEFINED; recorded outside rendering. */
static void image_to_general(VkImage img, VkImageAspectFlags aspect)
{
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    end_rendering();
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

/* layers: 1 = a 2D image, 6 = a cube map (cube view); levels: mip levels. */
static int make_image_ml(uint32_t w, uint32_t h, uint32_t layers, uint32_t levels, VkFormat fmt,
                         VkImageUsageFlags usage, VkImageAspectFlags aspect,
                         VkImage *img, VkImageView *view, VkDeviceMemory *mem)
{
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements rq;

    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent.width = w;
    ci.extent.height = h;
    ci.extent.depth = 1;
    ci.mipLevels = levels;
    ci.arrayLayers = layers;
    if (layers == 6)
        ci.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s_dev, &ci, NULL, img) != VK_SUCCESS)
        return 0;
    vkGetImageMemoryRequirements(s_dev, *img, &rq);
    *mem = alloc_mem(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!*mem || vkBindImageMemory(s_dev, *img, *mem, 0) != VK_SUCCESS) {
        vkDestroyImage(s_dev, *img, NULL);
        if (*mem) vkFreeMemory(s_dev, *mem, NULL);
        *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE;
        return 0;
    }
    vi.image = *img;
    vi.viewType = layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect & ~VK_IMAGE_ASPECT_STENCIL_BIT;
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = layers;
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (vkCreateImageView(s_dev, &vi, NULL, view) != VK_SUCCESS) {
        vkDestroyImage(s_dev, *img, NULL);
        vkFreeMemory(s_dev, *mem, NULL);
        *img = VK_NULL_HANDLE; *mem = VK_NULL_HANDLE;
        return 0;
    }
    image_to_general(*img, aspect);
    return 1;
}

static int make_image_n(uint32_t w, uint32_t h, uint32_t layers, VkFormat fmt,
                        VkImageUsageFlags usage, VkImageAspectFlags aspect,
                        VkImage *img, VkImageView *view, VkDeviceMemory *mem)
{
    return make_image_ml(w, h, layers, 1, fmt, usage, aspect, img, view, mem);
}

static int make_image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage,
                      VkImageAspectFlags aspect, VkImage *img, VkImageView *view,
                      VkDeviceMemory *mem)
{
    return make_image_n(w, h, 1, fmt, usage, aspect, img, view, mem);
}

/* ── Surfaces ─────────────────────────────────────────────────────── */

static VkSurf *surf_find(uint32_t va)
{
    int i;
    for (i = 0; i < VK_MAX_SURF; i++)
        if (s_surf[i].image && s_surf[i].va == va)
            return &s_surf[i];
    return NULL;
}

static void clear_image_color(VkImage img, float r, float g, float b, float a)
{
    VkClearColorValue c = { { r, g, b, a } };
    VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
                                   VK_REMAINING_ARRAY_LAYERS };
    end_rendering();
    vkCmdClearColorImage(s_cb, img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &rg);
    s_transfer_pending = 1;
}

static VkSurf *surf_get(uint32_t va, uint32_t w, uint32_t h, uint32_t aa_sx, uint32_t aa_sy)
{
    VkSurf *s = surf_find(va), *victim = NULL;
    int i;

    /* h is the surface clip, not the allocation (NFSU2's split screen clips
     * the back buffer to each player's half): keep the surface while the
     * clip fits, grow it when it does not. Same as nv2a_gl.c. */
    if (s && s->w == w && s->h >= h) {
        s->used = s_frame;
        return s;
    }
    if (s && s->w == w && s->h > h)
        h = s->h;
    if (!s) {
        for (i = 0; i < VK_MAX_SURF; i++) {
            if (!s_surf[i].image) { victim = &s_surf[i]; break; }
            if (!victim || s_surf[i].used < victim->used) victim = &s_surf[i];
        }
        s = victim;
    }
    if (s->image) {
        if (s_rt == s) end_rendering(), s_rt = NULL;
        if (s_last == s) s_last = NULL;
        garbage_add(s->image, s->view, s->mem);
    }
    memset(s, 0, sizeof *s);
    s->va = va; s->w = w; s->h = h; s->used = s_frame;
    s->aa_sx = aa_sx; s->aa_sy = aa_sy;
    stored_size(w, h, &s->pw, &s->ph);
    if (!make_image(s->pw, s->ph, s_surf_fmt,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &s->image, &s->view, &s->mem)) {
        LOGE("surface 0x%08X %ux%u: image creation failed\n", va, w, h);
        memset(s, 0, sizeof *s);
        return NULL;
    }
    s->fmt = s_surf_fmt;
    clear_image_color(s->image, 0, 0, 0, 1);
    if (s_trace)
        LOGE("surface 0x%08X %ux%u (aa %ux%u, stored %ux%u)\n", va, w, h, aa_sx, aa_sy,
             s->pw, s->ph);
    return s;
}

/* A new render scale (nv2a_vk_scale_pct), at a flip, outside rendering:
 * every surface is rebuilt at its new stored size with its pixels scaled
 * over -- render targets the title keeps across frames (glow accumulators,
 * reflection faces, the frame being presented) do not go black -- and the
 * depth buffers are dropped; depth_get makes new ones on the next draw. */
static void rescale_surfaces(double k)
{
    int i, copied = 0;

    s_scale = k;
    s_scale_x = k * s_xratio;
    fprintf(stderr, "  [VK] rendering at %g x %g%s\n", s_scale_x, k,
            s_square ? ", square pixels" : "");
    for (i = 0; i < VK_MAX_SURF; i++) {
        VkSurf *s = &s_surf[i];
        VkImage img; VkImageView view; VkDeviceMemory mem;
        VkImageBlit bl;
        uint32_t pw, ph;
        if (!s->image)
            continue;
        stored_size(s->w, s->h, &pw, &ph);
        if (pw == s->pw && ph == s->ph)
            continue;
        if (!make_image(pw, ph, s_surf_fmt,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT, &img, &view, &mem)) {
            LOGE("surface 0x%08X %ux%u: image creation failed\n", s->va, pw, ph);
            continue;
        }
        if (!copied) {
            barrier_all();
            copied = 1;
        }
        memset(&bl, 0, sizeof bl);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.layerCount = 1;
        bl.srcOffsets[1].x = (int32_t)s->pw;
        bl.srcOffsets[1].y = (int32_t)s->ph;
        bl.srcOffsets[1].z = 1;
        bl.dstSubresource = bl.srcSubresource;
        bl.dstOffsets[1].x = (int32_t)pw;
        bl.dstOffsets[1].y = (int32_t)ph;
        bl.dstOffsets[1].z = 1;
        vkCmdBlitImage(s_cb, s->image, VK_IMAGE_LAYOUT_GENERAL, img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        s_transfer_pending = 1;
        garbage_add(s->image, s->view, s->mem);
        s->image = img; s->view = view; s->mem = mem;
        s->pw = pw; s->ph = ph;
        s->gen++;                       /* cube maps built from it refill */
    }
    for (i = 0; i < VK_MAX_DEPTH; i++)
        if (s_depth[i].image) {
            garbage_add(s_depth[i].image, s_depth[i].view, s_depth[i].mem);
            garbage_add(VK_NULL_HANDLE, s_depth[i].zview, VK_NULL_HANDLE);
            memset(&s_depth[i], 0, sizeof s_depth[i]);
        }
    if (copied)
        barrier_all();
}

static VkDepthBuf *depth_get(uint32_t va, uint32_t pw, uint32_t ph)
{
    VkDepthBuf *d, *victim = NULL;
    int i;

    for (i = 0; i < VK_MAX_DEPTH; i++) {
        if (s_depth[i].image && s_depth[i].va == va && s_depth[i].pw == pw && s_depth[i].ph == ph) {
            s_depth[i].used = s_frame;
            return &s_depth[i];
        }
        if (!victim || (victim->image && (!s_depth[i].image || s_depth[i].used < victim->used)))
            victim = &s_depth[i];
    }
    d = victim;
    if (d->image) {
        if (s_rt_depth == d) end_rendering(), s_rt = NULL, s_rt_depth = NULL;
        garbage_add(d->image, d->view, d->mem);
        garbage_add(VK_NULL_HANDLE, d->zview, VK_NULL_HANDLE);
    }
    memset(d, 0, sizeof *d);
    d->va = va; d->pw = pw; d->ph = ph; d->used = s_frame;
    if (!make_image(pw, ph, s_depth_fmt, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (neon_on() ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
                    &d->image, &d->view, &d->mem)) {
        LOGE("depth 0x%08X %ux%u: image creation failed\n", va, pw, ph);
        memset(d, 0, sizeof *d);
        return NULL;
    }
    {
        VkClearDepthStencilValue z = { 1.0f, 0 };
        VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
        vkCmdClearDepthStencilImage(s_cb, d->image, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
        s_transfer_pending = 1;
    }
    if (s_trace)
        LOGE("depth 0x%08X %ux%u\n", va, pw, ph);
    return d;
}

/* The target of a draw or clear: surface (created on first use) and the
 * depth buffer of its zeta address. */
static VkSurf *target(const Nv2aSurface *sf, uint32_t zeta_va, VkDepthBuf **dout)
{
    uint32_t bpp = sf->bytes_per_pixel ? sf->bytes_per_pixel : 4;
    uint32_t w = sf->pitch ? sf->pitch / bpp : sf->width;
    uint32_t h = sf->clip_y + sf->height;   /* the clip need not start at 0 */
    VkSurf *s;

    *dout = NULL;
    if (w < sf->clip_x + sf->width) w = sf->clip_x + sf->width;
    if (!w || !h || !sf->color_va || w > 4096 || h > 4096)
        return NULL;
    s = surf_get(sf->color_va, w, h, sf->aa_sx ? sf->aa_sx : 1, sf->aa_sy ? sf->aa_sy : 1);
    if (s && zeta_va)
        *dout = depth_get(zeta_va, s->pw, s->ph);
    if (s)
        s_last = s;
    return s;
}

/* ── Textures ─────────────────────────────────────────────────────── */

typedef struct {
    uint32_t va, color, w, h, pitch, hash, bytes;
    uint32_t face;              /* cube map: bytes per face; 0 = 2D */
    uint32_t levels;            /* mip levels in the image */
    uint32_t palette_va, palette_reg;   /* format 0x0B: the palette it was decoded with */
    VkImage image; VkImageView view; VkDeviceMemory mem;
    VkFormat fmt;
    uint32_t used, checked;
} VkTex;

/* RECOMP_VK_MIPS=0: level 0 only (the old look). RECOMP_VK_ANISO=<n>:
 * anisotropic filtering of mipmapped textures, 1 = off (default 16, capped
 * by the device). RECOMP_VK_LOD_BIAS: their mip bias. */
static int   s_mips = 1;
static float s_aniso = 16.0f, s_lod_bias = -0.25f;

#define VK_MAX_TEX 1024
#define TEX_BUCKETS 2048
static VkTex    s_tex[VK_MAX_TEX];
static uint16_t s_tex_head[TEX_BUCKETS], s_tex_next[VK_MAX_TEX];
static uint64_t s_tex_bytes;
static uint32_t s_palette_reg, s_palette_va;
static VkImage  s_dummy_img;
static VkImageView s_dummy_view;
static VkDeviceMemory s_dummy_mem;
/* A transparent black cube, for a cube map stage with nothing to sample. */
static VkImage  s_dummy_cube_img;
static VkImageView s_dummy_cube_view;
static VkDeviceMemory s_dummy_cube_mem;

uint64_t nv2a_gl_texture_bytes(void) { return s_tex_bytes; }
uint32_t nv2a_gl_frame_count(void) { return s_frame; }

static uint32_t tex_bucket(uint32_t va, uint32_t color, uint32_t w, uint32_t h)
{
    uint32_t k = va ^ (color << 24) ^ (w << 12) ^ (h << 4);
    k ^= k >> 15; k *= 0x2C1B3C6Du; k ^= k >> 12;
    return k & (TEX_BUCKETS - 1);
}
static void tex_index_add(VkTex *t)
{
    uint32_t b = tex_bucket(t->va, t->color, t->w, t->h);
    uint16_t i = (uint16_t)(t - s_tex);
    s_tex_next[i] = s_tex_head[b];
    s_tex_head[b] = (uint16_t)(i + 1);
}
static void tex_index_del(VkTex *t)
{
    uint16_t *at = &s_tex_head[tex_bucket(t->va, t->color, t->w, t->h)];
    uint16_t i = (uint16_t)(t - s_tex);
    while (*at) {
        if (*at == i + 1) { *at = s_tex_next[i]; return; }
        at = &s_tex_next[*at - 1];
    }
}

static int tex_size_from_format(uint32_t color)
{
    if (color >= 0x0C && color <= 0x0F)
        return 1;
    switch (color) {
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x16: case 0x17: case 0x18: case 0x1B: case 0x1C: case 0x1D:
    case 0x1E: case 0x1F: case 0x20: case 0x24: case 0x25: case 0x26:
    case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x34: case 0x35:
    case 0x36: case 0x37: case 0x40: case 0x41: case 0x43: case 0x44:
    case 0x45: case 0x46:
        return 0;
    default:
        return 1;
    }
}

static uint32_t bytes_hash(uint32_t va, uint32_t bytes)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + va;
    uint32_t h = 2166136261u ^ bytes, step, i;
    if (!bytes)
        return h;
    step = bytes / 256;
    if (step < 4) step = 4;
    step &= ~3u;
    for (i = 0; i + 4 <= bytes; i += step) {
        uint32_t w;
        memcpy(&w, mem + i, 4);
        h = (h ^ w) * 16777619u;
    }
    memcpy(&i, mem + bytes - 4, 4);
    return (h ^ i) * 16777619u;
}

static uint32_t tex_bytes(uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    if (color == 0x0C) return ((w + 3) / 4) * ((h + 3) / 4) * 8;
    if (color == 0x0E || color == 0x0F) return ((w + 3) / 4) * ((h + 3) / 4) * 16;
    if (pitch) return pitch * h;
    return w * h * 4;
}

static uint32_t swizzle_index(uint32_t u, uint32_t v, uint32_t w, uint32_t h)
{
    uint32_t out = 0, bit = 0, mw = w - 1, mh = h - 1, m;
    for (m = 1; mw >= m || mh >= m; m <<= 1) {
        if (mw >= m) { if (u & m) out |= 1u << bit; bit++; }
        if (mh >= m) { if (v & m) out |= 1u << bit; bit++; }
    }
    return out;
}

/* The swizzle splits into an x part and a y part (their bits never share a
 * position), so a whole image needs two small tables instead of a bit loop
 * per texel: index(u, v) = s_swz_x[u] | s_swz_y[v]. */
static uint32_t s_swz_x[4096], s_swz_y[4096], s_swz_w, s_swz_h;

static void swizzle_tables(uint32_t w, uint32_t h)
{
    uint32_t i;
    if (w == s_swz_w && h == s_swz_h)
        return;
    for (i = 0; i < w; i++) s_swz_x[i] = swizzle_index(i, 0, w, h);
    for (i = 0; i < h; i++) s_swz_y[i] = swizzle_index(0, i, w, h);
    s_swz_w = w;
    s_swz_h = h;
}

static int decode_indexed(uint32_t va, uint32_t w, uint32_t h, uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t entries = 256u >> ((s_palette_reg >> 2) & 3);
    const uint8_t *idx = mem + va;
    uint32_t x, y;
    uint32_t pal[256];
    if (!(s_palette_reg & ~0x3Fu))
        return 0;
    memcpy(pal, mem + s_palette_va, entries * 4);
    for (x = entries; x < 256; x++)
        pal[x] = pal[0];                     /* past the end reads entry 0 */
    swizzle_tables(w, h);
    for (y = 0; y < h; y++) {
        const uint8_t *row = idx + s_swz_y[y];
        uint32_t *o = out + (size_t)y * w;
        for (x = 0; x < w; x++)
            o[x] = pal[row[s_swz_x[x]]];
    }
    return 1;
}

static void tex_free(VkTex *t)
{
    garbage_add(t->image, t->view, t->mem);
    s_tex_bytes -= t->bytes;
    tex_index_del(t);
    memset(t, 0, sizeof *t);
}

static void tex_account(VkTex *t, uint32_t bytes)
{
    static uint64_t budget;
    s_hz_texs++;
    s_hz_tex_bytes += bytes;
    if (!budget) {
        const char *e = getenv("RECOMP_GL_TEX_MB");
        budget = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 256) << 20;
    }
    s_tex_bytes += (uint64_t)bytes - t->bytes;
    t->bytes = bytes;
    while (s_tex_bytes > budget) {
        VkTex *lru = NULL;
        uint32_t i;
        for (i = 0; i < VK_MAX_TEX; i++) {
            VkTex *c = &s_tex[i];
            if (c->image && c != t && c->used != s_frame && (!lru || c->used < lru->used))
                lru = c;
        }
        if (!lru)
            break;
        tex_free(lru);
    }
}

/* Copy the image's texels, already in the ring at `at` (row length
 * `row_texels`, 0 = tight), into mip level `level` of layer `layer`. */
static void tex_copy_from_ring(VkTex *t, VkDeviceSize at, uint32_t row_texels,
                               uint32_t layer, uint32_t level)
{
    VkBufferImageCopy rg;

    end_rendering();
    if (!level)
        barrier_all();
    memset(&rg, 0, sizeof rg);
    rg.bufferOffset = at;
    rg.bufferRowLength = row_texels;
    rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rg.imageSubresource.mipLevel = level;
    rg.imageSubresource.baseArrayLayer = layer;
    rg.imageSubresource.layerCount = 1;
    rg.imageExtent.width = t->w >> level ? t->w >> level : 1;
    rg.imageExtent.height = t->h >> level ? t->h >> level : 1;
    rg.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cb, s_f->ring, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    s_transfer_pending = 1;
}

/* Copy `bytes` at `src` (row length `row_texels`, 0 = tight) into the image. */
static void tex_upload(VkTex *t, const void *src, uint32_t bytes, uint32_t row_texels,
                       uint32_t layer, uint32_t level)
{
    void *dst;
    VkDeviceSize at = ring_alloc(bytes, 16, &dst);

    if (!dst)
        return;
    memcpy(dst, src, bytes);
    tex_copy_from_ring(t, at, row_texels, layer, level);
}

/* Mip levels 1.. of every layer from level 0, by GPU blits (decoded
 * textures: building them costs no CPU, unlike decoding the title's). */
static void gen_mips(VkImage img, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers)
{
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    uint32_t l;

    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    for (l = 1; l < levels; l++) {
        VkImageBlit bl;
        vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &mb, 0, NULL, 0, NULL);
        memset(&bl, 0, sizeof bl);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.mipLevel = l - 1;
        bl.srcSubresource.layerCount = layers;
        bl.srcOffsets[1].x = (int32_t)w;
        bl.srcOffsets[1].y = (int32_t)h;
        bl.srcOffsets[1].z = 1;
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
        bl.dstSubresource = bl.srcSubresource;
        bl.dstSubresource.mipLevel = l;
        bl.dstOffsets[1].x = (int32_t)w;
        bl.dstOffsets[1].y = (int32_t)h;
        bl.dstOffsets[1].z = 1;
        vkCmdBlitImage(s_cb, img, VK_IMAGE_LAYOUT_GENERAL, img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        s_transfer_pending = 1;
    }
}

static uint32_t full_levels(uint32_t w, uint32_t h)
{
    uint32_t n = 1;
    while ((w > h ? w : h) >> n) n++;
    return n;
}

/* Cube map faces follow each other, each with its mip chain, padded to 128
 * bytes (xemu's NV2A_CUBEMAP_FACE_ALIGNMENT); +X -X +Y -Y +Z -Z, the same
 * order and texel orientation as Vulkan's cube layers. */
static uint32_t cube_face_bytes(uint32_t color, uint32_t w, uint32_t h, uint32_t levels)
{
    uint32_t n = 0, l;

    if (!levels)
        levels = 1;
    for (l = 0; l < levels; l++) {
        n += tex_bytes(color, w, h, 0);
        w = w > 1 ? w / 2 : 1;
        h = h > 1 ? h / 2 : 1;
    }
    return (n + 127) & ~127u;
}

/* One 2D image (layer 0) or cube face from guest memory at va. */
static void tex_fill(VkTex *t, uint32_t va, uint32_t layer)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t color = t->color, w = t->w, h = t->h, pitch = t->pitch, *px;
    Nv2aTexture nt;
    VkDeviceSize at;
    void *map;

    if (t->fmt != VK_FORMAT_B8G8R8A8_UNORM) {
        /* DXT as it is, with the title's mip levels (they follow level 0). */
        uint32_t l, lw = w, lh = h;
        for (l = 0; l < t->levels; l++) {
            uint32_t n = tex_bytes(color, lw, lh, 0);
            tex_upload(t, mem + va, n, 0, layer, l);
            va += n;
            lw = lw > 1 ? lw / 2 : 1;
            lh = lh > 1 ? lh / 2 : 1;
        }
        return;
    }
    if (color == 0x12 && pitch && !(pitch & 3) && pitch / 4 >= w) {
        /* Linear A8R8G8B8 (movie frames): the bytes are B8G8R8A8 already. */
        tex_upload(t, mem + va, pitch * (h - 1) + w * 4, pitch / 4, layer, 0);
        return;
    }
    /* Everything else is decoded straight into the upload ring. */
    at = ring_alloc(w * h * 4, 16, &map);
    px = (uint32_t *)map;
    if (!px)
        return;
    if (color == 0x06 || color == 0x07) {
        const uint32_t *src = (const uint32_t *)(mem + va);
        uint32_t x, y, fill = color == 0x07 ? 0xFF000000u : 0;
        swizzle_tables(w, h);
        for (y = 0; y < h; y++) {
            const uint32_t *row = src + s_swz_y[y];
            uint32_t *out = px + (size_t)y * w;
            for (x = 0; x < w; x++)
                out[x] = row[s_swz_x[x]] | fill;
        }
    } else {
        int ok;
        memset(&nt, 0, sizeof nt);
        nt.offset = va; nt.width = w; nt.height = h; nt.pitch = pitch; nt.color = color;
        nt.addr_u = nt.addr_v = 1;
        ok = color == 0x0B ? decode_indexed(va, w, h, px)
                           : nv2a_backend_decode_texture(&nt, px);
        if (!ok) {
            uint32_t k;
            for (k = 0; k < w * h; k++)
                px[k] = 0xFFFF00FFu;
            if (s_trace)
                LOGE("texture 0x%08X format 0x%02X not decodable\n", va, color);
        }
    }
    tex_copy_from_ring(t, at, 0, layer, 0);
}

/* ── Texture packs ─────────────────────────────────────────────────────
 * The game side (NFSU2: src/texture_pack.c) knows which guest textures a
 * pack replaces: nv2a_vk_texpack_lookup(va, w, h) gives a stable id and
 * the DDS file, or -1. The file is read and parsed on a loader thread (the
 * texture shows as it is meanwhile), uploaded here at most 32 MB a frame,
 * and kept by id -- the same texture streamed in again at another address
 * reuses it. DXT1/3/5 and 32-bit RGB(A) DDS, with their own mip levels;
 * larger than the device takes (or RECOMP_TEXPACK_MAX_SIZE), from the
 * first level that fits. RECOMP_TEXPACK_MB: memory for replacements
 * (default 2048, least recently used dropped first). */
int (*nv2a_vk_texpack_lookup)(uint32_t va, uint32_t w, uint32_t h, const char **path);

typedef struct {
    int id;                     /* -1: free */
    int state;                  /* 1 loading, 2 ready, 3 failed */
    VkImage image; VkImageView view; VkDeviceMemory mem;
    uint32_t bytes, levels, used;
} RepTex;
#define REP_SIZE 4096           /* power of two */
static RepTex   s_rep[REP_SIZE];
static int      s_rep_init;
static uint64_t s_rep_bytes, s_rep_budget;
static uint32_t s_rep_frame_bytes, s_rep_frame, s_rep_levels;

/* Loader thread: jobs in, parsed files out. */
typedef struct {
    int id;
    char *path;
    uint8_t *data;              /* level 0, 1, ... back to back */
    uint32_t size, w, h, levels;
    VkFormat fmt;
} RepJob;
#define REP_Q 256
static RepJob   s_rep_in[REP_Q], s_rep_out[REP_Q];
static int      s_rep_in_n, s_rep_out_n;
static pthread_mutex_t s_rep_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_rep_cv = PTHREAD_COND_INITIALIZER;

static uint32_t dds_level_bytes(VkFormat f, uint32_t w, uint32_t h)
{
    uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
    if (f == VK_FORMAT_BC1_RGBA_UNORM_BLOCK)
        return bw * bh * 8;
    if (f == VK_FORMAT_BC2_UNORM_BLOCK || f == VK_FORMAT_BC3_UNORM_BLOCK)
        return bw * bh * 16;
    return w * h * 4;
}

/* Reads and checks one DDS file; 0 = unusable. */
static int dds_load(RepJob *j)
{
    FILE *f = fopen(j->path, "rb");
    uint8_t hd[128];
    uint32_t pff, fourcc, bits, rmask, amask, mips, l, w, h, need = 0, opaque = 0;
    long size;

    if (!f)
        return 0;
    if (fread(hd, 1, 128, f) != 128 || memcmp(hd, "DDS ", 4)) {
        fclose(f);
        return 0;
    }
    memcpy(&h, hd + 12, 4);
    memcpy(&w, hd + 16, 4);
    memcpy(&mips, hd + 28, 4);
    memcpy(&pff, hd + 80, 4);
    memcpy(&fourcc, hd + 84, 4);
    memcpy(&bits, hd + 88, 4);
    memcpy(&rmask, hd + 92, 4);
    memcpy(&amask, hd + 104, 4);
    if (!w || !h || w > 65536 || h > 65536) {
        fclose(f);
        return 0;
    }
    if (pff & 4) {
        if (!s_have_bc) { fclose(f); return 0; }
        if (!memcmp(&fourcc, "DXT1", 4)) j->fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        else if (!memcmp(&fourcc, "DXT3", 4)) j->fmt = VK_FORMAT_BC2_UNORM_BLOCK;
        else if (!memcmp(&fourcc, "DXT5", 4)) j->fmt = VK_FORMAT_BC3_UNORM_BLOCK;
        else { fclose(f); return 0; }
    } else if ((pff & 0x40) && bits == 32) {
        j->fmt = rmask == 0xFFu ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
        opaque = !(pff & 1) || !amask;
    } else {
        fclose(f);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f) - 128;
    if (!mips) mips = 1;
    if (mips > full_levels(w, h)) mips = full_levels(w, h);
    {   /* larger than the device (or RECOMP_TEXPACK_MAX_SIZE) takes: start
         * at the first mip level that fits */
        static uint32_t cap;
        uint32_t skip = 0;
        if (!cap) {
            const char *e = getenv("RECOMP_TEXPACK_MAX_SIZE");
            cap = e && atoi(e) >= 64 ? (uint32_t)atoi(e) : 16384;
            if (cap > s_max_size) cap = s_max_size;
        }
        while ((w > cap || h > cap) && mips > 1) {
            skip += dds_level_bytes(j->fmt, w, h);
            w = w > 1 ? w / 2 : 1;
            h = h > 1 ? h / 2 : 1;
            mips--;
        }
        if (w > cap || h > cap || (long)skip >= size) {
            fclose(f);
            return 0;
        }
        size -= (long)skip;
        fseek(f, 128 + (long)skip, SEEK_SET);
    }
    for (l = 0; l < mips; l++) {          /* as many levels as the file holds */
        uint32_t n = dds_level_bytes(j->fmt, w >> l ? w >> l : 1, h >> l ? h >> l : 1);
        if ((long)(need + n) > size)
            break;
        need += n;
    }
    if (!l || !(j->data = malloc(need)) || fread(j->data, 1, need, f) != need) {
        free(j->data);
        j->data = NULL;
        fclose(f);
        return 0;
    }
    fclose(f);
    if (opaque)
        for (l = 3; l < need; l += 4)
            j->data[l] = 0xFF;
    j->w = w; j->h = h; j->levels = l; j->size = need;
    return 1;
}

static void *rep_loader(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_rep_mx);
    for (;;) {
        RepJob j;
        while (!s_rep_in_n)
            pthread_cond_wait(&s_rep_cv, &s_rep_mx);
        j = s_rep_in[--s_rep_in_n];
        pthread_mutex_unlock(&s_rep_mx);
        if (!dds_load(&j)) {
            j.data = NULL;
            fprintf(stderr, "  [VK] texture pack: %s not usable (not DXT1/3/5 or 32-bit RGB(A))\n",
                    j.path);
        }
        pthread_mutex_lock(&s_rep_mx);
        if (s_rep_out_n < REP_Q)
            s_rep_out[s_rep_out_n++] = j;
        else
            free(j.data);
        free(j.path);
    }
    return NULL;
}

static RepTex *rep_find(int id, int add)
{
    uint32_t i = ((uint32_t)id * 2654435761u) >> 20 & (REP_SIZE - 1), k;
    if (!s_rep_init) {
        const char *e = getenv("RECOMP_TEXPACK_MB");
        pthread_t th;
        for (k = 0; k < REP_SIZE; k++) s_rep[k].id = -1;
        s_rep_budget = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 2048) << 20;
        if (pthread_create(&th, NULL, rep_loader, NULL) == 0)
            pthread_detach(th);
        s_rep_init = 1;
    }
    for (k = 0; k < REP_SIZE; k++, i = (i + 1) & (REP_SIZE - 1)) {
        if (s_rep[i].id == id)
            return &s_rep[i];
        if (s_rep[i].id < 0) {
            if (!add)
                return NULL;
            memset(&s_rep[i], 0, sizeof s_rep[i]);
            s_rep[i].id = id;
            return &s_rep[i];
        }
    }
    return NULL;
}

static void rep_drop(RepTex *r)
{
    if (r->image)
        garbage_add(r->image, r->view, r->mem);
    s_rep_bytes -= r->bytes;
    r->image = VK_NULL_HANDLE; r->view = VK_NULL_HANDLE; r->mem = VK_NULL_HANDLE;
    r->bytes = 0;
    r->state = 0;               /* loaded again if asked for */
}

/* Parsed files -> images, at most 32 MB a frame. Outside rendering. */
static void rep_upload_ready(void)
{
    if (s_rep_frame != s_frame) {
        s_rep_frame = s_frame;
        s_rep_frame_bytes = 0;
    }
    for (;;) {
        RepJob j;
        RepTex *r;
        uint32_t l, w, h, off = 0;
        pthread_mutex_lock(&s_rep_mx);
        if (!s_rep_out_n || (s_rep_frame_bytes && s_rep_frame_bytes + s_rep_out[s_rep_out_n - 1].size > (32u << 20))) {
            pthread_mutex_unlock(&s_rep_mx);
            return;
        }
        j = s_rep_out[--s_rep_out_n];
        pthread_mutex_unlock(&s_rep_mx);
        r = rep_find(j.id, 0);
        if (!r || r->state != 1) {
            free(j.data);
            continue;
        }
        if (!j.data || !make_image_ml(j.w, j.h, 1, j.levels, j.fmt,
                                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT, &r->image, &r->view, &r->mem)) {
            r->state = 3;
            free(j.data);
            continue;
        }
        for (l = 0, w = j.w, h = j.h; l < j.levels; l++) {
            uint32_t n = dds_level_bytes(j.fmt, w, h);
            void *dst;
            VkDeviceSize at = ring_alloc(n, 16, &dst);
            VkBufferImageCopy rg;
            if (!dst)
                break;
            memcpy(dst, j.data + off, n);
            off += n;
            end_rendering();
            if (!l)
                barrier_all();
            memset(&rg, 0, sizeof rg);
            rg.bufferOffset = at;
            rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            rg.imageSubresource.mipLevel = l;
            rg.imageSubresource.layerCount = 1;
            rg.imageExtent.width = w;
            rg.imageExtent.height = h;
            rg.imageExtent.depth = 1;
            vkCmdCopyBufferToImage(s_cb, s_f->ring, r->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            s_transfer_pending = 1;
            w = w > 1 ? w / 2 : 1;
            h = h > 1 ? h / 2 : 1;
        }
        free(j.data);
        r->state = 2;
        r->levels = j.levels;
        r->bytes = j.size;
        r->used = s_frame;
        s_rep_bytes += j.size;
        s_rep_frame_bytes += j.size;
        while (s_rep_bytes > s_rep_budget) {
            RepTex *lru = NULL;
            uint32_t k;
            for (k = 0; k < REP_SIZE; k++)
                if (s_rep[k].id >= 0 && s_rep[k].state == 2 && &s_rep[k] != r
                    && s_rep[k].used != s_frame && (!lru || s_rep[k].used < lru->used))
                    lru = &s_rep[k];
            if (!lru)
                break;
            rep_drop(lru);
        }
    }
}

/* The replacement for the texture at va, if one is ready (its mip levels
 * in s_rep_levels); asks for it to be loaded otherwise. */
static VkImageView rep_get(uint32_t va, uint32_t w, uint32_t h)
{
    const char *path = NULL;
    int id;
    RepTex *r;

    s_rep_levels = 0;
    if (!nv2a_vk_texpack_lookup || (id = nv2a_vk_texpack_lookup(va, w, h, &path)) < 0)
        return VK_NULL_HANDLE;
    if (!(r = rep_find(id, 1)))
        return VK_NULL_HANDLE;
    if (!r->state) {
        pthread_mutex_lock(&s_rep_mx);
        if (s_rep_in_n < REP_Q && (s_rep_in[s_rep_in_n].path = strdup(path)) != NULL) {
            s_rep_in[s_rep_in_n].id = id;
            s_rep_in[s_rep_in_n].data = NULL;
            s_rep_in_n++;
            r->state = 1;
            pthread_cond_signal(&s_rep_cv);
            {
                static unsigned logged;
                if (logged++ < 24)
                    fprintf(stderr, "  [VK] texture pack: %08X %ux%u -> %s\n", va, w, h, path);
            }
        }
        pthread_mutex_unlock(&s_rep_mx);
    }
    if (r->state == 1)
        rep_upload_ready();
    if (r->state != 2)
        return VK_NULL_HANDLE;
    r->used = s_frame;
    s_rep_levels = r->levels;
    return r->view;
}

/* face: bytes per cube face (cube_face_bytes), 0 for a 2D texture;
 * levels: mip levels to sample (1 = none). */
static VkImageView tex_get(uint32_t va, uint32_t color, uint32_t w, uint32_t h, uint32_t pitch,
                           uint32_t face, uint32_t levels)
{
    VkTex *t = NULL, *victim = NULL;
    uint32_t i, hash;
    VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    uint32_t layers = face ? 6 : 1, f, size;

    if (s_have_bc && color == 0x0C) fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    if (s_have_bc && color == 0x0E) fmt = VK_FORMAT_BC2_UNORM_BLOCK;
    if (s_have_bc && color == 0x0F) fmt = VK_FORMAT_BC3_UNORM_BLOCK;

    s_rep_levels = 0;
    if (!face && !pitch && nv2a_vk_texpack_lookup) {
        VkImageView rv = rep_get(va, w, h);
        if (rv)
            return rv;
    }

    for (i = s_tex_head[tex_bucket(va, color, w, h)]; i; i = s_tex_next[i - 1]) {
        VkTex *c = &s_tex[i - 1];
        if (c->image && c->va == va && c->color == color && c->w == w && c->h == h
            && c->face == face && c->pitch == pitch && c->levels == levels && c->fmt == fmt
            && (color != 0x0B || (c->palette_va == s_palette_va && c->palette_reg == s_palette_reg))) {
            t = c;
            break;
        }
    }
    if (t && t->checked == s_frame) {
        t->used = s_frame;
        return t->view;
    }
    size = tex_bytes(color, w, h, pitch);
    if (!face && fmt != VK_FORMAT_B8G8R8A8_UNORM) {
        /* DXT mip levels are uploaded from guest memory (they follow level 0),
         * so a change to them alone must re-upload too. */
        uint32_t lw = w, lh = h, level;
        for (level = 1; level < levels; level++) {
            lw = lw > 1 ? lw / 2 : 1; lh = lh > 1 ? lh / 2 : 1;
            size += tex_bytes(color, lw, lh, 0);
        }
    }
    hash = bytes_hash(va, face ? face * 6 : size);
    if (color == 0x0B)
        hash ^= bytes_hash(s_palette_va, 1024) * 31u;
    if (t && t->hash == hash) {
        t->used = t->checked = s_frame;
        return t->view;
    }
    if (s_tex_changes < 0) {
        const char *e = getenv("RECOMP_TEX_CHANGES");
        s_tex_changes = e && atoi(e) > 0;
    }
    if (t && s_tex_changes)
        fprintf(stderr, "[tex] frame %u: %08X format %02X %ux%u changed\n",
                s_frame, va, color, w, h);
    if (!t) {
        for (i = 0; i < VK_MAX_TEX; i++) {
            VkTex *c = &s_tex[i];
            if (!c->image) { if (!victim || victim->image) victim = c; }
            else if (!victim || (victim->image && c->used < victim->used)) victim = c;
        }
        t = victim;
        if (t->image)
            tex_free(t);
        t->va = va; t->color = color; t->w = w; t->h = h; t->pitch = pitch; t->fmt = fmt;
        t->face = face; t->levels = levels;
        t->palette_va = s_palette_va; t->palette_reg = s_palette_reg;
        VT("texture %08X fmt %02X %ux%u pitch %u%s\n", va, color, w, h, pitch,
           face ? " cube" : "");
        if (!make_image_ml(w, h, layers, levels, fmt,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, &t->image, &t->view, &t->mem)) {
            memset(t, 0, sizeof *t);
            return face ? s_dummy_cube_view : s_dummy_view;
        }
        tex_index_add(t);
        {   /* RECOMP_TEX_SIG=1: each new texture's first 64 bytes (texture packs) */
            static int sig = -1;
            if (sig < 0) sig = getenv("RECOMP_TEX_SIG") && *getenv("RECOMP_TEX_SIG") == '1';
            if (sig && !face) {
                const uint8_t *m = (const uint8_t *)xbox_GetMemoryOffset() + va;
                char hex[129];
                int q;
                for (q = 0; q < 64; q++)
                    sprintf(hex + 2 * q, "%02x", m[q]);
                fprintf(stderr, "[texsig] %08X %ux%u %02X %u %s\n", va, w, h, color, levels, hex);
            }
        }
        if (s_trace)
            LOGE("texture 0x%08X format 0x%02X %ux%u pitch %u%s\n", va, color, w, h, pitch,
                 face ? " cube" : "");
    }
    t->hash = hash;
    t->used = t->checked = s_frame;

    for (f = 0; f < layers; f++)
        tex_fill(t, va + f * face, f);
    if (fmt == VK_FORMAT_B8G8R8A8_UNORM && levels > 1)
        gen_mips(t->image, w, h, levels, layers);
    size = fmt != VK_FORMAT_B8G8R8A8_UNORM ? tex_bytes(color, w, h, 0) : w * h * 4;
    if (levels > 1)
        size += size / 3;                   /* the mip chain */
    tex_account(t, size * layers);
    return t->view;
}

/* A cube map whose faces the title renders (race car reflections: six
 * 128x128 targets, one per face, every frame). The faces exist only as
 * surface images, so the cube is assembled from them on the GPU, again
 * whenever a face was drawn into since the last copy. */
typedef struct {
    uint32_t va, w, h, face, size, levels;
    VkImage image; VkImageView view; VkDeviceMemory mem;
    VkSurf  *src[6];
    uint32_t gen[6];
    uint32_t used;
} VkCube;
#define VK_MAX_CUBE 4
static VkCube s_cube[VK_MAX_CUBE];

static VkImageView cube_from_surfaces(uint32_t va, uint32_t w, uint32_t h, uint32_t face,
                                      VkSurf *faces[6])
{
    VkCube *c = NULL;
    uint32_t f, size = 0;
    int i, copied = 0;

    for (f = 0; f < 6; f++)
        if (faces[f] && to_stored(w, faces[f]->pw, faces[f]->w) > size)
            size = to_stored(w, faces[f]->pw, faces[f]->w);
    for (i = 0; i < VK_MAX_CUBE; i++)
        if (s_cube[i].image && s_cube[i].va == va && s_cube[i].w == w && s_cube[i].h == h
            && s_cube[i].face == face && s_cube[i].size == size) {
            c = &s_cube[i];
            break;
        }
    if (!c) {
        for (i = 0; i < VK_MAX_CUBE; i++)
            if (!c || !s_cube[i].image || (c->image && s_cube[i].used < c->used))
                c = &s_cube[i];
        if (c->image)
            garbage_add(c->image, c->view, c->mem);
        memset(c, 0, sizeof *c);
        /* Mipmapped (sampled trilinear, bind_stage): a reflection on a
         * curved or distant body no longer sparkles. */
        c->levels = s_mips ? full_levels(size, size) : 1;
        if (!make_image_ml(size, size, 6, c->levels, VK_FORMAT_B8G8R8A8_UNORM,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, &c->image, &c->view, &c->mem)) {
            memset(c, 0, sizeof *c);
            return s_dummy_cube_view;
        }
        clear_image_color(c->image, 0, 0, 0, 0);
        c->va = va; c->w = w; c->h = h; c->face = face; c->size = size;
        if (s_trace)
            LOGE("cube 0x%08X %ux%u from surfaces (stored %u)\n", va, w, h, size);
    }
    c->used = s_frame;
    for (f = 0; f < 6; f++) {
        VkSurf *sf = faces[f];
        VkImageBlit bl;
        if (!sf || (c->src[f] == sf && c->gen[f] == sf->gen))
            continue;
        if (!copied) {
            end_rendering();
            barrier_all();
            copied = 1;
        }
        memset(&bl, 0, sizeof bl);
        bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.layerCount = 1;
        bl.srcOffsets[1].x = (int32_t)to_stored(w, sf->pw, sf->w);
        bl.srcOffsets[1].y = (int32_t)to_stored(h, sf->ph, sf->h);
        bl.srcOffsets[1].z = 1;
        bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.dstSubresource.baseArrayLayer = f;
        bl.dstSubresource.layerCount = 1;
        bl.dstOffsets[1].x = (int32_t)size;
        bl.dstOffsets[1].y = (int32_t)size;
        bl.dstOffsets[1].z = 1;
        vkCmdBlitImage(s_cb, sf->image, VK_IMAGE_LAYOUT_GENERAL, c->image,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        s_transfer_pending = 1;
        c->src[f] = sf;
        c->gen[f] = sf->gen;
    }
    if (copied) {
        if (c->levels > 1)
            gen_mips(c->image, size, size, c->levels, 6);
        barrier_all();
    }
    return c->view;
}

/* Samplers: wrap u, wrap v, mag, min, mipmapped. */
typedef struct { uint32_t key; VkSampler s; } SamplerEnt;
static SamplerEnt s_samplers[512];
static int s_nsamplers;

static VkSamplerAddressMode wrap_mode(uint32_t m)
{
    switch (m) {
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 5:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static VkSampler sampler_get(uint32_t key)
{
    VkSamplerCreateInfo ci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    int i;
    for (i = 0; i < s_nsamplers; i++)
        if (s_samplers[i].key == key)
            return s_samplers[i].s;
    ci.addressModeU = wrap_mode(key & 0xF);
    ci.addressModeV = wrap_mode((key >> 8) & 0xF);
    ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    ci.magFilter = (key & 0x10000) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.minFilter = (key & 0x20000) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.maxLod = 0.0f;
    if (key & 0x40000) {
        /* The title's mipmapped filters, always trilinear (GPU time only). */
        ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        ci.maxLod = VK_LOD_CLAMP_NONE;
        ci.mipLodBias = s_lod_bias;
        if (key >> 20) {
            ci.anisotropyEnable = VK_TRUE;
            ci.maxAnisotropy = (float)(key >> 20);
        }
    }
    ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (s_nsamplers == 512)
        s_nsamplers = 0;                    /* never in practice: 6 x 6 x 8 keys x levels */
    if (vkCreateSampler(s_dev, &ci, NULL, &s_samplers[s_nsamplers].s) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    s_samplers[s_nsamplers].key = key;
    return s_samplers[s_nsamplers++].s;
}

/* A surface kept taller than its clip (surf_get) and sampled as a texture
 * of the clip's size: texcoords cover the w x h texels at the top left, not
 * the whole surface. A texture of the surface's logical or real size keeps
 * the old full-surface mapping (anti-aliased surfaces). */
static void rt_scale(uint32_t w, uint32_t h, uint32_t sw, uint32_t sh,
                     uint32_t aa_sx, uint32_t aa_sy, float scale[2])
{
    uint32_t lw = sw / (aa_sx ? aa_sx : 1), lh = sh / (aa_sy ? aa_sy : 1);

    if (w < lw) scale[0] *= (float)w / (float)lw;
    if (h < lh) scale[1] *= (float)h / (float)lh;
}

/* Car reflections on/off at run time, for a game option (NFSU2: Options ->
 * Video). Read on the executor thread at every cube stage bind. */
volatile int nv2a_vk_cube_maps = 1;

/* Stage i: its image view (a surface or a cached texture), sampler and
 * texcoord scale. Records uploads, so call it outside rendering or accept
 * that it ends the pass. */
static void bind_stage(const uint32_t *regs, int i, float scale[2], VkDescriptorImageInfo *out,
                       VkSurf **sampled)
{
    /* Texture mode CUBE_MAP: the shader declares a samplerCube (gl_psh.c),
     * so the descriptor must be a cube view whatever is bound. */
    int cube = ((regs[0x1E70 / 4] >> (5 * i)) & 0x1F) == 3;
    /* RECOMP_VK_CUBE=0, or the title's option (nv2a_vk_cube_maps): cube
     * stages sample the black dummy (no car reflections, the old look). */
    static int cube_env = -1;
    if (cube_env < 0) {
        const char *e = getenv("RECOMP_VK_CUBE");
        cube_env = !(e && *e == '0');
    }
    int cube_on = cube_env && nv2a_vk_cube_maps;
    uint32_t base = (0x1B00u + (uint32_t)i * 0x40u) / 4;
    uint32_t control0 = regs[base + 3];
    uint32_t format = regs[base + 1];
    uint32_t color = (format >> 8) & 0xFF;
    uint32_t va, w, h, pitch = 0, addr, filter, key, levels = 1, minf;
    int dyn_cube = 0;
    VkSurf *rt;

    scale[0] = scale[1] = 1.0f;
    out->imageView = cube ? s_dummy_cube_view : s_dummy_view;
    out->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    out->sampler = sampler_get(0);
    *sampled = NULL;
    if (!(control0 & 0x40000000u) || !regs[base])
        return;
    va = s_batch->tex_va[i];
    if (tex_size_from_format(color)) {
        uint32_t most;
        w = 1u << ((format >> 20) & 0xF);
        h = 1u << ((format >> 24) & 0xF);
        /* SET_TEXTURE_FORMAT [19:16]: mip levels, down to 1x1 at most. */
        most = full_levels(w, h);
        levels = (format >> 16) & 0xF;
        if (!levels || !s_mips) levels = 1;
        if (levels > most) levels = most;
    } else {
        uint32_t rect = regs[base + 7];
        w = rect >> 16;
        h = rect & 0xFFFF;
        pitch = regs[base + 4] >> 16;
        if (w) scale[0] = 1.0f / (float)w;
        if (h) scale[1] = 1.0f / (float)h;
    }
    if (!w || !h || w > 4096 || h > 4096)
        return;
    s_palette_reg = regs[base + 8];
    s_palette_va = s_batch->pal_va[i];
    rt = cube ? NULL : surf_find(va);
    if (cube) {
        /* SET_TEXTURE_FORMAT bit 2: CUBEMAP_ENABLE; mip levels in [19:16]. */
        if (cube_on && (format & 4)) {
            uint32_t face = cube_face_bytes(color, w, h, (format >> 16) & 0xF), f;
            VkSurf *faces[6];
            int any = 0;
            for (f = 0; f < 6; f++)
                any |= (faces[f] = surf_find(va + f * face)) != NULL;
            if (any) {
                out->imageView = cube_from_surfaces(va, w, h, face, faces);
                levels = s_mips ? 2 : 1;            /* has a chain: see below */
                dyn_cube = 1;
            } else {
                uint32_t texs = s_hz_texs;
                uint64_t t0 = hz_now();
                out->imageView = tex_get(va, color, w, h, 0, face, levels);
                if (s_hz_texs != texs)
                    s_hz_tex_ns += hz_now() - t0;
            }
        }
    } else if (rt) {
        out->imageView = rt->view;
        *sampled = rt;
        rt_scale(w, h, rt->w, rt->h, rt->aa_sx, rt->aa_sy, scale);
    } else {
        uint32_t texs = s_hz_texs;
        uint64_t t0 = hz_now();
        out->imageView = tex_get(va, color, w, h, pitch, 0, levels);
        if (s_hz_texs != texs)
            s_hz_tex_ns += hz_now() - t0;
        if (s_rep_levels && levels > 1)
            levels = s_rep_levels;          /* a texture pack's image, its own chain */
    }
    addr = regs[base + 2];
    filter = regs[base + 5];
    key = (addr & 0xF0F);
    minf = (filter >> 16) & 0xFF;
    if (((filter >> 24) & 0xF) == 1) key |= 0x10000;
    if (minf == 1) key |= 0x20000;
    /* MIN 3..6: the *_MIPMAP_* filters. */
    if (levels > 1 && ((minf >= 3 && minf <= 6) || (dyn_cube && minf != 1))) {
        int an = nv2a_vk_aniso;
        key |= 0x40000;
        if (an > (int)s_aniso) an = (int)s_aniso;
        if (an > 1 && !(key & 0x30000))
            key |= (uint32_t)an << 20;          /* bits 20..24: anisotropy */
    }
    out->sampler = sampler_get(key);
}

/* ── Shaders and pipelines ────────────────────────────────────────── */

static VkDescriptorSetLayout s_dsl;
static VkPipelineLayout      s_layout;
static VkPipelineCache       s_pcache;

typedef struct {
    uint64_t   vkey;
    Nv2aPshKey pkey;
    VkShaderModule vs, fs;
    VkShaderModule fs_nat;      /* fs without the alpha test, made on first use */
    char      *ppl;             /* per-pixel lighting: the vertex program's GLSL */
    int        cube;            /* samples a cube map: built for car-light mode ... */
    int        light_mode;      /* ... this one (nv2a_vk_car_light) */
    uint32_t   used;
    uint32_t   hash;
    int        next;
} VkProg;

#define VK_MAX_PROG 1024
#define PROG_BUCKETS 1024
static VkProg s_prog[VK_MAX_PROG];
static int s_prog_head[PROG_BUCKETS];
static uint32_t s_prog_made, s_prog_live;

uint32_t nv2a_gl_program_count(void) { return s_prog_live; }
/* The GL renderer's thread statistics; the Vulkan one records on the
 * executor's thread. */
void nv2a_gl_queue_stats(double secs, int *gl_idle_pct, int *exec_wait_pct)
{
    (void)secs;
    if (gl_idle_pct) *gl_idle_pct = 0;
    if (exec_wait_pct) *exec_wait_pct = 0;
}

typedef struct {
    glslang_stage_t stage;
    const char *src;
    uint32_t *words;
    size_t nwords;
    int ok;
} CompileJob;

static void *compile_thread(void *arg)
{
    CompileJob *j = (CompileJob *)arg;
    glslang_input_t in;
    glslang_shader_t *sh;
    glslang_program_t *pr;

    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = j->stage;
    in.client = GLSLANG_CLIENT_VULKAN;
    in.client_version = GLSLANG_TARGET_VULKAN_1_1;
    in.target_language = GLSLANG_TARGET_SPV;
    in.target_language_version = GLSLANG_TARGET_SPV_1_3;
    in.code = j->src;
    in.default_version = 450;
    in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_DEFAULT_BIT;
    in.resource = glslang_default_resource();
    sh = glslang_shader_create(&in);
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        LOGE("%s shader failed:\n%s\n", j->stage == GLSLANG_STAGE_VERTEX ? "vertex" : "fragment",
             glslang_shader_get_info_log(sh));
        if (s_trace)
            fprintf(stderr, "%s\n", j->src);
        glslang_shader_delete(sh);
        return NULL;
    }
    pr = glslang_program_create();
    glslang_program_add_shader(pr, sh);
    if (!glslang_program_link(pr, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        LOGE("link failed: %s\n", glslang_program_get_info_log(pr));
    } else {
        glslang_program_SPIRV_generate(pr, j->stage);
        j->nwords = glslang_program_SPIRV_get_size(pr);
        j->words = (uint32_t *)malloc(j->nwords * 4);
        if (j->words) {
            glslang_program_SPIRV_get(pr, j->words);
            j->ok = 1;
        }
    }
    glslang_program_delete(pr);
    glslang_shader_delete(sh);
    return NULL;
}

/* ── Caches across runs ───────────────────────────────────────────
 *
 * A program compiled at first use stalled a race start for ~1 s (glslang,
 * then NIR and NAK inside NVK: ~50 ms each on the console). Three files, next
 * to the NRO (the current directory on Linux); RECOMP_PROG_CACHE=0 disables
 * them all, =<path> moves the program list:
 *   progcache.bin    what each program was built from -- the GL renderer's
 *                    records, shared (the format does not depend on the back end)
 *   vkspirv.bin      glslang's output by hash of the GLSL source
 *   vkpipes.bin      the pipeline variants seen (program + fixed state)
 *   vkpipecache.bin  the driver's VkPipelineCache (NAK binaries), saved while
 *                    running whenever pipelines were added
 * At start-up every recorded program and pipeline is built before the title
 * draws. */
static int s_prewarming;
static int s_cache_off = -1;

static const char *cache_dir(void)
{
#if defined(__SWITCH__)
    return "sdmc:/switch/nfsu2x/";
#else
    return "";
#endif
}

static int cache_path(char *out, size_t cap, const char *name)
{
    if (s_cache_off < 0) {
        const char *e = getenv("RECOMP_PROG_CACHE");
        s_cache_off = e && e[0] == '0' && !e[1];
    }
    if (s_cache_off)
        return 0;
    if (!strcmp(name, "progcache.bin")) {
        const char *e = getenv("RECOMP_PROG_CACHE");
        if (e && *e) {
            snprintf(out, cap, "%s", e);
            return 1;
        }
    }
    snprintf(out, cap, "%s%s", cache_dir(), name);
    return 1;
}

#define SPV_MAGIC 0x31565053u                   /* "SPV1" */
typedef struct { uint64_t hash; uint32_t stage, nwords; uint32_t *words; } SpvEnt;
static SpvEnt *s_spv;
static uint32_t s_nspv, s_spv_cap, s_spv_hits;

static uint64_t text_hash(const char *t, uint32_t stage)
{
    uint64_t h = 1469598103934665603ull ^ stage;
    while (*t)
        h = (h ^ (uint8_t)*t++) * 1099511628211ull;
    return h;
}

static void spv_add(uint64_t hash, uint32_t stage, const uint32_t *w, uint32_t n)
{
    if (s_nspv == s_spv_cap) {
        s_spv_cap = s_spv_cap ? s_spv_cap * 2 : 256;
        s_spv = (SpvEnt *)realloc(s_spv, s_spv_cap * sizeof *s_spv);
    }
    s_spv[s_nspv].hash = hash;
    s_spv[s_nspv].stage = stage;
    s_spv[s_nspv].nwords = n;
    s_spv[s_nspv].words = (uint32_t *)malloc((size_t)n * 4);
    memcpy(s_spv[s_nspv].words, w, (size_t)n * 4);
    s_nspv++;
}

static const SpvEnt *spv_find(uint64_t hash, uint32_t stage)
{
    uint32_t i;
    for (i = 0; i < s_nspv; i++)
        if (s_spv[i].hash == hash && s_spv[i].stage == stage)
            return &s_spv[i];
    return NULL;
}

static void spv_load(void)
{
    char path[256];
    FILE *f;
    uint32_t hdr[4];
    if (!cache_path(path, sizeof path, "vkspirv.bin") || !(f = fopen(path, "rb")))
        return;
    while (fread(hdr, sizeof hdr, 1, f) == 1) {
        uint64_t hash;
        uint32_t *w;
        if (hdr[0] != SPV_MAGIC || hdr[3] > (1u << 22))
            break;
        memcpy(&hash, &hdr[1], 8);
        w = (uint32_t *)malloc((size_t)hdr[3] * 8 + 8);
        if (!w || fread(w, 4, hdr[3], f) != hdr[3]) { free(w); break; }
        /* the stage is in the word after the header */
        spv_add(hash, w[0], w + 1, hdr[3] - 1);
        free(w);
    }
    fclose(f);
}

static void spv_append(uint64_t hash, uint32_t stage, const uint32_t *w, uint32_t n)
{
    char path[256];
    FILE *f;
    uint32_t hdr[4];
    if (!cache_path(path, sizeof path, "vkspirv.bin") || !(f = fopen(path, "ab")))
        return;
    hdr[0] = SPV_MAGIC;
    memcpy(&hdr[1], &hash, 8);
    hdr[3] = n + 1;
    fwrite(hdr, sizeof hdr, 1, f);
    fwrite(&stage, 4, 1, f);
    fwrite(w, 4, n, f);
    fclose(f);
}

/* GLSL to a shader module. glslang's parser recurses deeply: it runs on a
 * thread with a 4 MB stack (the executor's is smaller). */
static VkShaderModule compile(glslang_stage_t stage, const char *src)
{
    CompileJob j = { stage, src, NULL, 0, 0 };
    pthread_t t;
    pthread_attr_t at;
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule m = VK_NULL_HANDLE;

    uint64_t hash = text_hash(src, (uint32_t)stage);
    const SpvEnt *hit = spv_find(hash, (uint32_t)stage);

    if (hit) {
        s_spv_hits++;
        ci.codeSize = (size_t)hit->nwords * 4;
        ci.pCode = hit->words;
        vkCreateShaderModule(s_dev, &ci, NULL, &m);
        return m;
    }
    VT("compile %s (%u bytes of GLSL)\n", stage == GLSLANG_STAGE_VERTEX ? "vs" : "fs",
       (unsigned)strlen(src));
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 4u << 20);
    if (pthread_create(&t, &at, compile_thread, &j) == 0)
        pthread_join(t, NULL);
    else
        compile_thread(&j);
    pthread_attr_destroy(&at);
    if (!j.ok)
        return VK_NULL_HANDLE;
    ci.codeSize = j.nwords * 4;
    ci.pCode = j.words;
    VT("  SPIR-V %u words -> vkCreateShaderModule\n", (unsigned)j.nwords);
    vkCreateShaderModule(s_dev, &ci, NULL, &m);
    spv_add(hash, (uint32_t)stage, j.words, (uint32_t)j.nwords);
    spv_append(hash, (uint32_t)stage, j.words, (uint32_t)j.nwords);
    free(j.words);
    return m;
}

static uint64_t prog_hash(const Nv2aRawBatch *b)
{
    uint64_t h = 1469598103934665603ull;
    uint32_t pc, k;
    for (pc = b->vp_start; pc < b->vp_slots; pc++) {
        for (k = 0; k < 4; k++)
            h = (h ^ b->vp_program[pc][k]) * 1099511628211ull;
        if (b->vp_program[pc][3] & 1)
            break;
    }
    return h ? h : 1;
}

static uint32_t prog_bucket(uint64_t vkey, const Nv2aPshKey *pk)
{
    const uint32_t *w = (const uint32_t *)pk;
    uint64_t h = vkey ^ 1469598103934665603ull;
    size_t i;
    for (i = 0; i < sizeof *pk / 4; i++)
        h = (h ^ w[i]) * 1099511628211ull;
    return (uint32_t)(h ^ (h >> 32)) & (PROG_BUCKETS - 1);
}

static void pipes_forget_prog(int prog);

/* progcache.bin records: nv2a_gl.c's ProgRec, byte for byte. */
#define PROG_REC_MAGIC 0x4350564Eu              /* "NVPC" */
typedef struct {
    uint32_t   magic, xform, vp_start, slots;
    Nv2aPshKey pk;
    uint32_t   prog[136][4];
} ProgRec;

static void prog_rec_fill(ProgRec *rec, const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    memset(rec, 0, sizeof *rec);
    rec->magic = PROG_REC_MAGIC;
    rec->xform = b->xform == 2 ? 2 : 1;
    rec->pk = *pk;
    if (rec->xform == 2 && b->vp_program && b->vp_slots <= 136) {
        rec->vp_start = b->vp_start;
        rec->slots = b->vp_slots;
        memcpy(rec->prog, b->vp_program, (size_t)b->vp_slots * 16);
    }
}

static void prog_rec_append(const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    char path[256];
    ProgRec rec;
    FILE *f;
    if (s_prewarming || !cache_path(path, sizeof path, "progcache.bin"))
        return;
    prog_rec_fill(&rec, b, pk);
    if ((f = fopen(path, "ab"))) {
        fwrite(&rec, sizeof rec, 1, f);
        fclose(f);
    }
}

/* The batch a record describes (vertex program slots in rec). */
static void prog_rec_batch(const ProgRec *rec, Nv2aRawBatch *bb, uint32_t n)
{
    memset(bb, 0, sizeof *bb);
    bb->xform = rec->xform;
    bb->vp_program = (const uint32_t (*)[4])rec->prog;
    bb->vp_slots = rec->slots ? rec->slots : 136;
    bb->vp_start = rec->vp_start;
    bb->vp_prog_gen = 0x80000000u + n;          /* hash it: not an executor version */
}

/* ── Per-pixel lighting (RECOMP_VK_PIXEL_LIGHT) ─────────────────────
 * The title lights in its vertex programs. NFSU2's car paint (the program
 * whose combiner samples the reflection cube) evaluates a quadratic
 * environment-light function of the normal for the diffuse colour (oD0),
 * the same of the reflection vector raised to a power for the specular
 * (oD1), the reflection vector for the cube (oT1) and a Fresnel factor
 * (oT2) -- per vertex, so on 2004 car meshes highlights smear and blotch
 * across big triangles. For such programs the fragment shader runs the
 * vertex program again per pixel, on the interpolated object-space
 * position and the renormalised normal, and hands its oD0/oD1/oT1/oT2 to
 * the unchanged combiner: the title's own lighting, evaluated per pixel.
 * Taken: a vertex program whose combiner samples a cube map, that reads
 * the normal (v2) and no attribute past v2. Vulkan only, off unless
 * RECOMP_VK_PIXEL_LIGHT=1 (steamdeck.c sets it on the Deck).
 *
 * nv2a_vk_car_light (NFSU2: Options -> Video -> Car Lighting): 0 the
 * title's per-vertex lighting, 1 per pixel, 2 enhanced -- per pixel, and
 * for NFSU2's car paint program (PPL_CAR, whose constants are known:
 * c141 = the eye in object space, stage 1 = the reflection cube, oT2 = the
 * reflection amount) a Schlick Fresnel term scales the reflection up (to 2.5x)
 * at grazing angles, and the bright parts of the reflected cube
 * (street lights, neon) add on top as glints. Cube programs remember the
 * mode they were built for and are rebuilt when it changes. */
#define PPL_CAR 0x49D9ED90A6DB68FFull
volatile int nv2a_vk_car_light = 1;
static int s_ppl = -1;

static int ppl_on(void)
{
    if (s_ppl < 0) {
        /* Off unless asked for (the Steam Deck build sets it at boot). */
        const char *e = getenv("RECOMP_VK_PIXEL_LIGHT");
        s_ppl = e && *e == '1';
    }
    return s_ppl && nv2a_vk_car_light > 0;
}

/* The mode a cube program is built for now. */
static int ppl_mode(void)
{
    return ppl_on() ? (nv2a_vk_car_light >= 2 ? 2 : 1) : 0;
}

static int pk_cube(const Nv2aPshKey *pk)
{
    int i;
    for (i = 0; i < 4; i++)
        if (((pk->shader_program >> (5 * i)) & 0x1F) == 3)
            return 1;
    return 0;
}

/* Enhanced shading for this program: the car paint, cube on stage 1. */
static int ppl_enh(uint64_t vkey, const Nv2aPshKey *pk)
{
    return ppl_mode() == 2 && vkey == PPL_CAR && ((pk->shader_program >> 5) & 0x1F) == 3;
}

/* A cached program still right for the current car-light mode. */
static int prog_mode_ok(const VkProg *p)
{
    return !p->cube || p->light_mode == ppl_mode();
}

static int ppl_wanted(const Nv2aPshKey *pk, const char *prog)
{
    int i;
    char reg[8];

    for (i = 0; i < 4; i++)
        if (((pk->shader_program >> (5 * i)) & 0x1F) == 3)
            break;
    if (i == 4 || !strstr(prog, "v2.") || !strstr(prog, "v0."))
        return 0;
    for (i = 3; i < 16; i++) {
        snprintf(reg, sizeof reg, "v%d.", i);
        if (strstr(prog, reg))
            return 0;
    }
    return strstr(prog, "oD0.") || strstr(prog, "oD1.") || strstr(prog, "oT1.");
}

/* Appends src to dst at *n (cap bytes); 0 when it does not fit. */
static int ppl_cat(char *dst, size_t cap, size_t *n, const char *src, size_t len)
{
    if (*n + len + 1 > cap)
        return 0;
    memcpy(dst + *n, src, len);
    *n += len;
    dst[*n] = 0;
    return 1;
}

/* The vertex shader: pass position, texcoord, normal and the instance's
 * constant block on to the fragment shader. 0 = unchanged. */
static int ppl_vs(char *vsrc, size_t cap)
{
    static char tmp[320 * 1024];
    static const char decl[] =
        "layout(location = 7) out vec4 vPP0; layout(location = 8) out vec4 vPP1;\n"
        "layout(location = 9) out vec4 vPP2; layout(location = 10) flat out int vPPi;\n";
    static const char set[] = " vPP0 = v0; vPP1 = v1; vPP2 = v2; vPPi = nv2a_ib;";
    char *m = strstr(vsrc, "void main()"), *call;
    size_t n = 0;

    if (!m || !(call = strstr(m, "nv2a_program();")))
        return 0;
    call += strlen("nv2a_program();");
    if (!ppl_cat(tmp, sizeof tmp, &n, vsrc, (size_t)(m - vsrc)) ||
        !ppl_cat(tmp, sizeof tmp, &n, decl, sizeof decl - 1) ||
        !ppl_cat(tmp, sizeof tmp, &n, m, (size_t)(call - m)) ||
        !ppl_cat(tmp, sizeof tmp, &n, set, sizeof set - 1) ||
        !ppl_cat(tmp, sizeof tmp, &n, call, strlen(call)) || n + 1 > cap)
        return 0;
    memcpy(vsrc, tmp, n + 1);
    return 1;
}

/* The fragment shader: the combiner (ps) renamed to nv2a_ps, fed by the
 * vertex program (prog) run per pixel. 0 = not possible. */
static int ppl_fs(const char *prog, const char *ps, char *out, size_t cap, int enh)
{
    /* Enhanced (PPL_CAR only): Fresnel into the reflection amount, ... */
    static const char enh_fresnel[] =
        "    vec3 pE = normalize(c[nv2a_ib + 141].xyz - v0.xyz);\n"
        "    float pF = pow(1.0 - clamp(dot(v2.xyz, pE), 0.0, 1.0), 5.0);\n"
        /* Scaled, not lifted toward 1: where the title keeps the
         * reflection off (its cube is wrong there -- road on the roof,
         * what is ahead on the rear fenders), it stays off. */
        "    oT2.xyz = min(clamp(oT2.xyz, 0.0, 1.0) * (1.0 + 1.5 * pF), 1.0);\n";
    /* ... and glints of the bright reflected lights after the combiner. */
    static const char enh_glint[] =
        "    vec3 pR = texture(t1, vT1.xyz).rgb;\n"
        "    float pL = dot(pR, vec3(0.299, 0.587, 0.114));\n"
        "    fragColor.rgb = min(fragColor.rgb + pR * smoothstep(0.55, 1.0, pL)\n"
        "                    * (0.45 + 0.55 * pF) * clamp(oT2.x, 0.0, 1.0), 1.0);\n";
    static const struct { const char *from, *to; } ren[] = {
        { "in vec4 vD0;", "in vec4 vD0_i; vec4 vD0;" },
        { "in vec4 vD1;", "in vec4 vD1_i; vec4 vD1;" },
        { "in vec4 vT1;", "in vec4 vT1_i; vec4 vT1;" },
        { "in vec4 vT2;", "in vec4 vT2_i; vec4 vT2;" },
        { "void main() {", "void nv2a_ps() {" },
    };
    static const char decl[] =
        "layout(location = 7) in vec4 vPP0; layout(location = 8) in vec4 vPP1;\n"
        "layout(location = 9) in vec4 vPP2; layout(location = 10) flat in int vPPi;\n"
        "layout(std140, set = 0, binding = 6) uniform VsC { vec4 c[192 * 16]; };\n"
        "int nv2a_ib;\n"
        "vec4 v0, v1, v2, v3, v4, v5, v6, v7, v8, v9, v10, v11, v12, v13, v14, v15;\n"
        "vec4 R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11;\n"
        "vec4 oPos, o1, o2, oD0, oD1, oFog, oPts, oB0, oB1, oT0, oT1, oT2, oT3;\n";
    static const char main1[] =
        "void main() {\n"
        "    float nl = length(vPP2.xyz);\n"
        "    v0 = vPP0; v1 = vPP1; v2 = vec4(nl > 0.0 ? vPP2.xyz / nl : vPP2.xyz, vPP2.w);\n"
        "    v3 = v4 = v5 = v6 = v7 = v8 = v9 = v10 = v11 = v12 = v13 = v14 = v15 = vec4(0.0);\n"
        "    nv2a_ib = vPPi;\n"
        "    R0 = R1 = R2 = R3 = R4 = R5 = R6 = R7 = R8 = R9 = R10 = R11 = vec4(0.0);\n"
        "    oPos = o1 = o2 = oFog = oPts = vec4(0.0);\n"
        "    oD0 = oD1 = oB0 = oB1 = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    oT0 = oT1 = oT2 = oT3 = vec4(0.0, 0.0, 0.0, 1.0);\n"
        "    nv2a_program();\n";
    const char *pre = nv2a_gl_vsh_prelude(), *h0, *h1, *p, *q;
    char line[96];
    size_t n = 0, i;

    /* nv2a_rcp .. nv2a_lit: the helpers the program calls; not the clip
     * code after them (it reads the vertex shader's uniform block). */
    h0 = strstr(pre, "float nv2a_rcp");
    h1 = h0 ? strstr(h0, "vec2 nv2a_snap") : NULL;
    if (!h1)
        return 0;
    /* ps with its inputs renamed, in order (each occurs once). */
    p = ps;
    for (i = 0; i < sizeof ren / sizeof ren[0]; i++) {
        q = strstr(p, ren[i].from);
        if (!q || !ppl_cat(out, cap, &n, p, (size_t)(q - p)) ||
            !ppl_cat(out, cap, &n, ren[i].to, strlen(ren[i].to)))
            return 0;
        p = q + strlen(ren[i].from);
        if (i == 3) {                   /* declarations end; main follows later */
            q = strstr(p, "void main() {");
            if (!q || !ppl_cat(out, cap, &n, p, (size_t)(q - p)) ||
                !ppl_cat(out, cap, &n, decl, sizeof decl - 1) ||
                !ppl_cat(out, cap, &n, h0, (size_t)(h1 - h0)) ||
                !ppl_cat(out, cap, &n, prog, strlen(prog)))
                return 0;
            p = q;
        }
    }
    if (!ppl_cat(out, cap, &n, p, strlen(p)) ||
        !ppl_cat(out, cap, &n, main1, sizeof main1 - 1) ||
        (enh && !ppl_cat(out, cap, &n, enh_fresnel, sizeof enh_fresnel - 1)))
        return 0;
    /* Only what the program writes replaces the interpolated value. */
    if (strstr(prog, "oD0.")) {
        snprintf(line, sizeof line, "    vD0 = clamp(oD0, 0.0, 1.0);\n");
        if (!ppl_cat(out, cap, &n, line, strlen(line))) return 0;
    } else if (!ppl_cat(out, cap, &n, "    vD0 = vD0_i;\n", 17)) return 0;
    if (strstr(prog, "oD1.")) {
        snprintf(line, sizeof line, "    vD1 = clamp(oD1, 0.0, 1.0);\n");
        if (!ppl_cat(out, cap, &n, line, strlen(line))) return 0;
    } else if (!ppl_cat(out, cap, &n, "    vD1 = vD1_i;\n", 17)) return 0;
    snprintf(line, sizeof line, "    vT1 = %s;\n    vT2 = %s;\n    nv2a_ps();\n",
             strstr(prog, "oT1.") ? "oT1" : "vT1_i", strstr(prog, "oT2.") ? "oT2" : "vT2_i");
    return ppl_cat(out, cap, &n, line, strlen(line)) &&
           (!enh || ppl_cat(out, cap, &n, enh_glint, sizeof enh_glint - 1)) &&
           ppl_cat(out, cap, &n, "}\n", 2);
}

static VkProg *prog_get(const Nv2aRawBatch *b, const Nv2aPshKey *pk)
{
    static uint32_t last_gen;
    static uint64_t last_vkey;
    static VkProg *last;
    static char vsrc[320 * 1024], fsrc[160 * 1024];
    uint64_t vkey = 0;
    uint32_t bucket;
    VkProg *p, *victim = NULL;
    int i;
    size_t n;

    if (b->xform == 2) {
        if (b->vp_prog_gen != last_gen || !last_vkey) {
            last_vkey = prog_hash(b);
            last_gen = b->vp_prog_gen;
        }
        vkey = last_vkey;
    }
    if (last && last->vs && last->vkey == vkey && !memcmp(&last->pkey, pk, sizeof *pk) && prog_mode_ok(last)) {
        last->used = s_frame;
        return last;
    }
    bucket = prog_bucket(vkey, pk);
    for (i = s_prog_head[bucket]; i; i = s_prog[i - 1].next) {
        VkProg *c = &s_prog[i - 1];
        if (c->vs && c->vkey == vkey && !memcmp(&c->pkey, pk, sizeof *pk) && prog_mode_ok(c)) {
            c->used = s_frame;
            last = c;
            return c;
        }
    }
    for (i = 0; i < VK_MAX_PROG; i++) {
        VkProg *c = &s_prog[i];
        if (!c->vs) { if (!victim || victim->vs) victim = c; }
        else if (!victim || (victim->vs && c->used < victim->used)) victim = c;
    }
    p = victim;
    last = NULL;
    if (p->vs) {
        int *at = &s_prog_head[p->hash], me = (int)(p - s_prog) + 1;
        while (*at) {
            if (*at == me) { *at = p->next; break; }
            at = &s_prog[*at - 1].next;
        }
        pipes_forget_prog((int)(p - s_prog));
        vkDestroyShaderModule(s_dev, p->vs, NULL);
        vkDestroyShaderModule(s_dev, p->fs, NULL);
        if (p->fs_nat) vkDestroyShaderModule(s_dev, p->fs_nat, NULL);
        free(p->ppl);
        s_prog_live--;
    }
    memset(p, 0, sizeof *p);

    n = (size_t)snprintf(vsrc, sizeof vsrc, "%s", nv2a_gl_vsh_prelude());
    if (vkey) {
        int k = nv2a_gl_vsh_program(b->vp_program, b->vp_slots, b->vp_start, vsrc + n, sizeof vsrc - n);
        if (k < 0)
            return NULL;
        if (ppl_on() && ppl_wanted(pk, vsrc + n)) {
            p->ppl = (char *)malloc((size_t)k + 1);
            if (p->ppl)
                memcpy(p->ppl, vsrc + n, (size_t)k + 1);
        }
        n += (size_t)k;
        snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_main_program());
    } else {
        snprintf(vsrc + n, sizeof vsrc - n, "%s", nv2a_gl_vsh_fixed());
    }
    if (nv2a_gl_psh(pk, fsrc, sizeof fsrc) < 0) {
        free(p->ppl);
        p->ppl = NULL;
        return NULL;
    }
    if (p->ppl) {
        static char ppl_src[128 * 1024];
        if (ppl_fs(p->ppl, fsrc, ppl_src, sizeof ppl_src, ppl_enh(vkey, pk)) && ppl_vs(vsrc, sizeof vsrc)) {
            memcpy(fsrc, ppl_src, strlen(ppl_src) + 1);
            LOGE("per-pixel lighting for vertex program %016llX\n", (unsigned long long)vkey);
        } else {
            free(p->ppl);
            p->ppl = NULL;
        }
    }
    p->vs = compile(GLSLANG_STAGE_VERTEX, vsrc);
    p->fs = compile(GLSLANG_STAGE_FRAGMENT, fsrc);
    if (!p->vs || !p->fs) {
        int was_ppl = p->ppl != NULL;
        if (p->vs) vkDestroyShaderModule(s_dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(s_dev, p->fs, NULL);
        free(p->ppl);
        memset(p, 0, sizeof *p);
        if (was_ppl) {                  /* never again; this one the title's way */
            LOGE("per-pixel lighting shader failed; off\n");
            s_ppl = 0;
            return prog_get(b, pk);
        }
        return NULL;
    }
    s_prog_live++;
    {   /* RECOMP_VK_SHADER_DUMP=<dir>: <dir>/<vkey>_<n>.vert/.frag per program */
        static const char *dir = (const char *)1;
        if (dir == (const char *)1)
            dir = getenv("RECOMP_VK_SHADER_DUMP");
        if (dir && *dir) {
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s/%016llX_%u.vert", dir, (unsigned long long)vkey, s_prog_made);
            if ((f = fopen(path, "w"))) { fputs(vsrc, f); fclose(f); }
            snprintf(path, sizeof path, "%s/%016llX_%u.frag", dir, (unsigned long long)vkey, s_prog_made);
            if ((f = fopen(path, "w"))) { fputs(fsrc, f); fclose(f); }
        }
    }
    if ((++s_prog_made % 100) == 0)
        LOGE("%u shader programs compiled (%u live)\n", s_prog_made, s_prog_live);
    p->vkey = vkey;
    p->pkey = *pk;
    p->cube = pk_cube(pk);
    p->light_mode = ppl_mode();
    p->used = s_frame;
    p->hash = bucket;
    p->next = s_prog_head[bucket];
    s_prog_head[bucket] = (int)(p - s_prog) + 1;
    last = p;
    prog_rec_append(b, pk);
    return p;
}

/* nat: the alpha test is off (or ALWAYS), so the fragment shader is the
 * one without its discard -- early depth testing stays possible. */
typedef struct {
    int      prog;
    uint32_t blend, bsrc, bdst, beq, cmask, depth, topo, nat;
} PipeKey;

typedef struct {
    PipeKey key;
    VkPipeline pipe;
    uint32_t hash;
    int next;
} PipeEnt;

#define VK_MAX_PIPE 4096
#define PIPE_BUCKETS 4096
static PipeEnt s_pipes[VK_MAX_PIPE];
static int s_pipe_head[PIPE_BUCKETS];
static int s_npipes;

static void pipes_forget_prog(int prog)
{
    int i;
    /* Rare (1024 live programs): drop every pipeline using it. */
    for (i = 0; i < s_npipes; i++) {
        PipeEnt *e = &s_pipes[i];
        if (e->pipe && e->key.prog == prog) {
            int *at = &s_pipe_head[e->hash], me = i + 1;
            while (*at) {
                if (*at == me) { *at = e->next; break; }
                at = &s_pipes[*at - 1].next;
            }
            garbage_add_pipe(e->pipe);               /* may still be in flight */
            e->pipe = VK_NULL_HANDLE;
        }
    }
}

static VkBlendFactor blend_factor(uint32_t v)
{
    switch (v) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp blend_op(uint32_t v)
{
    switch (v) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

/* vkpipes.bin: the program by what generated it, and the pipeline's own
 * state. */
#define PIPE_REC_MAGIC 0x4C504B56u              /* "VKPL" */
typedef struct {
    uint32_t   magic, nat;                      /* nat: was zero padding */
    uint64_t   vkey;
    Nv2aPshKey pk;
    uint32_t   blend, bsrc, bdst, beq, cmask, depth, topo;
} PipeRec;
static uint32_t s_pipes_unsaved;

static void pipe_rec_append(const PipeKey *k)
{
    char path[256];
    PipeRec rec;
    FILE *f;
    if (s_prewarming || !cache_path(path, sizeof path, "vkpipes.bin"))
        return;
    memset(&rec, 0, sizeof rec);
    rec.magic = PIPE_REC_MAGIC;
    rec.nat = k->nat;
    rec.vkey = s_prog[k->prog].vkey;
    rec.pk = s_prog[k->prog].pkey;
    rec.blend = k->blend; rec.bsrc = k->bsrc; rec.bdst = k->bdst; rec.beq = k->beq;
    rec.cmask = k->cmask; rec.depth = k->depth; rec.topo = k->topo;
    if ((f = fopen(path, "ab"))) {
        fwrite(&rec, sizeof rec, 1, f);
        fclose(f);
    }
}

static VkPipeline pipe_get(const PipeKey *k)
{
    const uint32_t *w = (const uint32_t *)k;
    uint32_t h = 2166136261u, i;
    int e;
    PipeEnt *pe;
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rci = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkFormat cfmt = s_surf_fmt;
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkProg *p = &s_prog[k->prog];

    for (i = 0; i < sizeof *k / 4; i++)
        h = (h ^ w[i]) * 16777619u;
    h &= PIPE_BUCKETS - 1;
    for (e = s_pipe_head[h]; e; e = s_pipes[e - 1].next)
        if (s_pipes[e - 1].pipe && !memcmp(&s_pipes[e - 1].key, k, sizeof *k))
            return s_pipes[e - 1].pipe;

    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = p->vs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = p->fs;
    if (k->nat) {
        if (!p->fs_nat) {
            static char fsrc[64 * 1024], ppl_src[128 * 1024];
            if (nv2a_gl_psh_no_alpha_test(&p->pkey, fsrc, sizeof fsrc) >= 0) {
                if (!p->ppl)
                    p->fs_nat = compile(GLSLANG_STAGE_FRAGMENT, fsrc);
                else if (ppl_fs(p->ppl, fsrc, ppl_src, sizeof ppl_src, ppl_enh(p->vkey, &p->pkey)))
                    p->fs_nat = compile(GLSLANG_STAGE_FRAGMENT, ppl_src);
            }
        }
        if (p->fs_nat)
            st[1].module = p->fs_nat;
    }
    st[1].pName = "main";
    ia.topology = k->topo == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : k->topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                               : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    rs.depthClampEnable = s_have_depth_clamp ? VK_TRUE : VK_FALSE;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ba, 0, sizeof ba);
    ba.blendEnable = k->blend ? VK_TRUE : VK_FALSE;
    ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = blend_factor(k->bsrc);
    ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = blend_factor(k->bdst);
    ba.colorBlendOp = ba.alphaBlendOp = blend_op(k->beq);
    ba.colorWriteMask = k->cmask;
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    dy.dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]);
    dy.pDynamicStates = dyn;
    rci.colorAttachmentCount = 1;
    rci.pColorAttachmentFormats = &cfmt;
    if (k->depth) {
        rci.depthAttachmentFormat = s_depth_fmt;
        rci.stencilAttachmentFormat = s_depth_fmt;
    }
    ci.pNext = &rci;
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
    ci.layout = s_layout;
    VT("vkCreateGraphicsPipelines prog %d blend %u cmask %X depth %u topo %u\n", k->prog, k->blend,
       k->cmask, k->depth, k->topo);
    if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &ci, NULL, &pipe) != VK_SUCCESS) {
        LOGE("pipeline creation failed\n");
        return VK_NULL_HANDLE;
    }
    if (s_npipes == VK_MAX_PIPE) {
        LOGE("pipeline table full\n");
        return pipe;                          /* leaks; never seen in practice */
    }
    pe = &s_pipes[s_npipes];
    pe->key = *k;
    pe->pipe = pipe;
    pe->hash = h;
    pe->next = s_pipe_head[h];
    s_pipe_head[h] = ++s_npipes;
    s_pipes_unsaved++;
    pipe_rec_append(k);
    return pipe;
}

static VkProg *prog_find(uint64_t vkey, const Nv2aPshKey *pk)
{
    int i;
    for (i = s_prog_head[prog_bucket(vkey, pk)]; i; i = s_prog[i - 1].next) {
        VkProg *c = &s_prog[i - 1];
        if (c->vs && c->vkey == vkey && !memcmp(&c->pkey, pk, sizeof *pk) && prog_mode_ok(c))
            return c;
    }
    return NULL;
}

static void *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    void *d = NULL;
    long n;
    *size = 0;
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0) {
        d = malloc((size_t)n);
        if (d && fread(d, 1, (size_t)n, f) == (size_t)n)
            *size = (size_t)n;
        else { free(d); d = NULL; }
    }
    fclose(f);
    return d;
}

static void pcache_save(void)
{
    char path[256], tmp[272];
    size_t n = 0;
    void *d;
    FILE *f;
    if (!s_pcache || !cache_path(path, sizeof path, "vkpipecache.bin"))
        return;
    if (vkGetPipelineCacheData(s_dev, s_pcache, &n, NULL) != VK_SUCCESS || !n)
        return;
    d = malloc(n);
    if (!d || vkGetPipelineCacheData(s_dev, s_pcache, &n, d) != VK_SUCCESS) { free(d); return; }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if ((f = fopen(tmp, "wb"))) {
        int ok = fwrite(d, 1, n, f) == n;
        fclose(f);
        if (ok) {
            remove(path);                  /* FAT: rename does not replace */
            rename(tmp, path);
        }
    }
    free(d);
    s_pipes_unsaved = 0;
}

static void prewarm(void)
{
    char path[256];
    FILE *f;
    uint64_t t0 = hz_now();
    uint32_t nprog = 0, npipe = 0, bad = 0;
    ProgRec rec;
    PipeRec pr;

    spv_load();
    s_prewarming = 1;
    if (cache_path(path, sizeof path, "progcache.bin") && (f = fopen(path, "rb"))) {
        while (fread(&rec, sizeof rec, 1, f) == 1) {
            Nv2aRawBatch bb;
            if (rec.magic != PROG_REC_MAGIC || rec.slots > 136) { bad++; break; }
            prog_rec_batch(&rec, &bb, nprog);
            if (prog_get(&bb, &rec.pk))
                nprog++;
        }
        fclose(f);
    }
    if (cache_path(path, sizeof path, "vkpipes.bin") && (f = fopen(path, "rb"))) {
        while (fread(&pr, sizeof pr, 1, f) == 1) {
            VkProg *p;
            PipeKey k;
            if (pr.magic != PIPE_REC_MAGIC) { bad++; break; }
            if (!(p = prog_find(pr.vkey, &pr.pk)))
                continue;
            memset(&k, 0, sizeof k);
            k.prog = (int)(p - s_prog);
            k.blend = pr.blend; k.bsrc = pr.bsrc; k.bdst = pr.bdst; k.beq = pr.beq;
            k.cmask = pr.cmask; k.depth = pr.depth; k.topo = pr.topo;
            k.nat = pr.nat ? 1 : 0;
            if (pipe_get(&k))
                npipe++;
        }
        fclose(f);
    }
    s_prewarming = 0;
    fprintf(stderr, "  [VK] prewarm: %u programs (%u SPIR-V from cache), %u pipelines in %.0f ms%s\n",
            nprog, s_spv_hits, npipe, (hz_now() - t0) / 1e6, bad ? " (a file ends in a bad record)" : "");
    if (s_pipes_unsaved)
        pcache_save();
}

/* ── Context ──────────────────────────────────────────────────────── */

static int create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR fmts[16];
    VkPresentModeKHR modes[8], mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t nf = 16, nm = 8, i;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };

    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_pd, s_surface, &caps) != VK_SUCCESS)
        return 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(s_pd, s_surface, &nf, fmts);
    vkGetPhysicalDeviceSurfacePresentModesKHR(s_pd, s_surface, &nm, modes);
    s_sc_format = fmts[0].format;
    for (i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            s_sc_format = fmts[i].format;
            ci.imageColorSpace = fmts[i].colorSpace;
            break;
        }
    /* The game paces itself (vblank emulation): presenting must not block
     * it. Horizon's immediate mode does not tear (nvnflinger composes);
     * elsewhere (a Steam Deck's desktop, any X11/Wayland screen) it does,
     * so mailbox comes first there and immediate only without it. */
#if defined(__SWITCH__)
    for (i = 0; i < nm; i++)
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = modes[i];
#endif
    for (i = 0; i < nm && mode == VK_PRESENT_MODE_FIFO_KHR; i++)
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = modes[i];
#if !defined(__SWITCH__)
    for (i = 0; i < nm && mode == VK_PRESENT_MODE_FIFO_KHR; i++)
        if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = modes[i];
#endif
    s_sc_extent = caps.currentExtent;
    if (s_sc_extent.width == 0xFFFFFFFFu) {
        /* The surface takes its size from the swapchain (Wayland): the
         * window's drawable size, not a fixed 1280x720 -- a fullscreen
         * window on the Deck's 1280x800 in Desktop Mode got a 16:9 image
         * with the picture pillarboxed inside it. */
        int w = 0, h = 0;
#if !defined(__SWITCH__)
        if (s_win)
            SDL_Vulkan_GetDrawableSize(s_win, &w, &h);
#endif
        s_sc_extent.width = w > 0 ? (uint32_t)w : 1280;
        s_sc_extent.height = h > 0 ? (uint32_t)h : 720;
        if (s_sc_extent.width < caps.minImageExtent.width)
            s_sc_extent.width = caps.minImageExtent.width;
        if (s_sc_extent.height < caps.minImageExtent.height)
            s_sc_extent.height = caps.minImageExtent.height;
        if (caps.maxImageExtent.width && s_sc_extent.width > caps.maxImageExtent.width)
            s_sc_extent.width = caps.maxImageExtent.width;
        if (caps.maxImageExtent.height && s_sc_extent.height > caps.maxImageExtent.height)
            s_sc_extent.height = caps.maxImageExtent.height;
    }
    ci.surface = s_surface;
    ci.minImageCount = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount)
        ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = s_sc_format;
    ci.imageExtent = s_sc_extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = s_swapchain;
    {
        VkSwapchainKHR sc;
        if (vkCreateSwapchainKHR(s_dev, &ci, NULL, &sc) != VK_SUCCESS)
            return 0;
        if (s_swapchain)
            vkDestroySwapchainKHR(s_dev, s_swapchain, NULL);
        s_swapchain = sc;
    }
    for (i = 0; i < 8; i++)
        if (s_sc_views[i]) {
            vkDestroyImageView(s_dev, s_sc_views[i], NULL);
            s_sc_views[i] = VK_NULL_HANDLE;
        }
    s_sc_count = 8;
    vkGetSwapchainImagesKHR(s_dev, s_swapchain, &s_sc_count, s_sc_images);
    for (i = 0; i < s_sc_count; i++) {
        if (!s_sc_rendered[i]) {
            VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            if (vkCreateSemaphore(s_dev, &sci, NULL, &s_sc_rendered[i]) != VK_SUCCESS)
                s_sc_rendered[i] = VK_NULL_HANDLE;
        }
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = s_sc_images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = s_sc_format;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(s_dev, &vi, NULL, &s_sc_views[i]) != VK_SUCCESS)
            s_sc_views[i] = VK_NULL_HANDLE;     /* that image falls back to the blit */
    }
    fprintf(stderr, "  [VK] swapchain %ux%u, %u images, format %d, present mode %d\n",
            s_sc_extent.width, s_sc_extent.height, s_sc_count, s_sc_format, mode);
    return 1;
}

static int ready(void)
{
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    const char *iext[8];
    uint32_t niext = 0, n, i;
    VkPhysicalDevice pds[8];
    VkPhysicalDeviceProperties pp;
    VkQueueFamilyProperties qf[8];
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT fvi =
        { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT feds =
        { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDeviceFeatures have;
    const char *dext[4];
    uint32_t ndext = 0;
    const char *layers[1];
    uint32_t nlayers = 0;

    if (s_state)
        return s_state > 0;
    s_state = -1;
    s_trace = getenv("RECOMP_GL_TRACE") != NULL;
    {
        const char *e = getenv("RECOMP_VK_TRACE");
        s_vtrace = e ? atoi(e) : 0;
    }
    nv2a_shader_vk = 1;
    glslang_initialize_process();

    iext[niext++] = VK_KHR_SURFACE_EXTENSION_NAME;
#if defined(__SWITCH__)
    iext[niext++] = VK_NN_VI_SURFACE_EXTENSION_NAME;
#else
    {
        const char *e = getenv("RECOMP_VK_HEADLESS");
        const char *drv = getenv("SDL_VIDEODRIVER");
        s_headless = (e && *e == '1') || (drv && !strcmp(drv, "offscreen"));
        if (!s_headless) {
            /* SDL2 turns text input on when video starts, and under Steam
             * (Steam Deck Game Mode) that opens the on-screen keyboard at
             * every launch. The title never types: no screen keyboard, and
             * text input off once the window exists. */
            SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
            if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
                s_headless = 1;
            } else {
                /* RECOMP_WINDOW_TITLE names the window; RECOMP_FULLSCREEN=1
                 * starts fullscreen (the title's default on a Steam Deck).
                 * F11 / Alt+Enter toggle it (vk_flip). */
                const char *title = getenv("RECOMP_WINDOW_TITLE");
                const char *fs = getenv("RECOMP_FULLSCREEN");
                Uint32 wf = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE;
                if (fs && *fs == '1')
                    wf |= SDL_WINDOW_FULLSCREEN_DESKTOP;
                s_win = SDL_CreateWindow(title && *title ? title : "NV2A (Vulkan)",
                                         SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                         1280, 720, wf);
                if (s_win)
                    SDL_StopTextInput();
                if (s_win && (wf & SDL_WINDOW_FULLSCREEN_DESKTOP))
                    SDL_ShowCursor(SDL_DISABLE);
                /* RECOMP_WINDOW_ICON: a .bmp for the taskbar/title bar. */
                {
                    const char *ip = getenv("RECOMP_WINDOW_ICON");
                    SDL_Surface *icon = s_win && ip && *ip ? SDL_LoadBMP(ip) : NULL;
                    if (icon) {
                        SDL_SetWindowIcon(s_win, icon);
                        SDL_FreeSurface(icon);
                    }
                }
                if (!s_win) {
                    s_headless = 1;
                } else {
                    unsigned int ne = 0;
                    const char *names[8];
                    SDL_Vulkan_GetInstanceExtensions(s_win, &ne, NULL);
                    if (ne > 6) ne = 6;
                    SDL_Vulkan_GetInstanceExtensions(s_win, &ne, names);
                    niext = 0;
                    for (i = 0; i < ne; i++)
                        iext[niext++] = names[i];
                }
            }
        }
        if (s_headless)
            niext = 0;
    }
    {
        const char *v = getenv("RECOMP_VK_VALIDATION");
        if (v && *v == '1')
            layers[nlayers++] = "VK_LAYER_KHRONOS_validation";
    }
    /* AMD (RADV, Steam Deck included): with delta colour compression many
     * textures came out as coloured noise (issue #45; RADV_DEBUG=nodcc
     * fixed it, validation clean). Draws may sample the surface they render
     * into, which DCC does not survive. RADV reads RADV_DEBUG when the
     * instance is created: nodcc is added unless RECOMP_VK_DCC=1. Other
     * drivers ignore the variable. */
    {
        const char *dcc = getenv("RECOMP_VK_DCC");
        const char *rd = getenv("RADV_DEBUG");
        if (!(dcc && *dcc == '1') && !(rd && strstr(rd, "nodcc"))) {
            char buf[256];
            snprintf(buf, sizeof buf, "%s%snodcc", rd ? rd : "", rd && *rd ? "," : "");
            setenv("RADV_DEBUG", buf, 1);
        }
    }
#endif
    ai.pApplicationName = "nfsu2x";
    ai.pEngineName = "xboxrecomp";
    ai.apiVersion = VK_API_VERSION_1_3;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = niext;
    ici.ppEnabledExtensionNames = iext;
    ici.enabledLayerCount = nlayers;
    ici.ppEnabledLayerNames = layers;
    if (vkCreateInstance(&ici, NULL, &s_inst) != VK_SUCCESS) {
        LOGE("vkCreateInstance failed\n");
        return 0;
    }
    n = 8;
    if (vkEnumeratePhysicalDevices(s_inst, &n, pds) != VK_SUCCESS || !n) {
        LOGE("no Vulkan device\n");
        return 0;
    }
    s_pd = pds[0];
    vkGetPhysicalDeviceProperties(s_pd, &pp);
    fprintf(stderr, "  [VK] %s, Vulkan %u.%u.%u\n", pp.deviceName, VK_API_VERSION_MAJOR(pp.apiVersion),
            VK_API_VERSION_MINOR(pp.apiVersion), VK_API_VERSION_PATCH(pp.apiVersion));
    s_ubo_align = pp.limits.minUniformBufferOffsetAlignment;
    s_ubo_range = pp.limits.maxUniformBufferRange;
    {
        const char *e = getenv("RECOMP_GL_SCALE");
        double k = e ? strtod(e, NULL) : 1.0;
        uint32_t m = pp.limits.maxImageDimension2D;
        /* The title's option, when it set one before we got here (NFSU2
         * loads it at boot, 1.5x by default): start at it rather than
         * rebuilding every surface at the first flip. */
        if (nv2a_vk_scale_pct >= 50)
            k = nv2a_vk_scale_pct / 100.0;
        if (pp.limits.maxFramebufferWidth < m) m = pp.limits.maxFramebufferWidth;
        if (pp.limits.maxFramebufferHeight < m) m = pp.limits.maxFramebufferHeight;
        s_max_size = m ? m : 4096;
        if (!(k > 0.0)) k = 1.0;                    /* unset, 0 or garbage */
        s_scale = k < 0.5 ? 0.5 : k > 4.0 ? 4.0 : k;
        e = getenv("RECOMP_VK_SQUARE");
        s_square_env = xbox_video_widescreen() && !(e && *e == '0');
        e = getenv("RECOMP_GL_SCALE_X");
        k = e ? strtod(e, NULL) : 0.0;
        if (k > 0.0)
            s_square_env = 0;
        s_square = s_square_env && nv2a_vk_square;
        if (k > 0.0)
            s_xratio = (k < 0.5 ? 0.5 : k > 4.0 * 4.0 / 3.0 ? 4.0 * 4.0 / 3.0 : k) / s_scale;
        s_scale_x = s_scale * s_xratio;
        if (s_scale != 1.0 || s_scale_x != 1.0 || s_square)
            fprintf(stderr, "  [VK] rendering at %g x %g (RECOMP_GL_SCALE[_X])%s, surfaces up to %u\n",
                    s_scale_x, s_scale, s_square ? ", square pixels" : "", s_max_size);
    }
    if (s_ubo_align < 16) s_ubo_align = 16;
    vkGetPhysicalDeviceMemoryProperties(s_pd, &s_memprops);
    vkGetPhysicalDeviceFeatures(s_pd, &have);
    s_have_bc = have.textureCompressionBC;
    s_have_depth_clamp = have.depthClamp;
    {
        const char *e = getenv("RECOMP_VK_MIPS");
        s_mips = !(e && *e == '0');
        e = getenv("RECOMP_VK_ANISO");
        if (e)
            s_aniso = (float)atof(e);
        e = getenv("RECOMP_VK_LOD_BIAS");
        if (e)
            s_lod_bias = (float)atof(e);
        if (s_lod_bias < -pp.limits.maxSamplerLodBias) s_lod_bias = -pp.limits.maxSamplerLodBias;
        if (s_lod_bias > pp.limits.maxSamplerLodBias) s_lod_bias = pp.limits.maxSamplerLodBias;
        if (!have.samplerAnisotropy || !s_mips || !(s_aniso > 1.0f))
            s_aniso = 1.0f;
        if (s_aniso > pp.limits.maxSamplerAnisotropy)
            s_aniso = pp.limits.maxSamplerAnisotropy;
    }
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_pd, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
            s_depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
        if (hiprec_wanted()) {
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
            vkGetPhysicalDeviceFormatProperties(s_pd, VK_FORMAT_R16G16B16A16_UNORM, &fp);
            if ((fp.optimalTilingFeatures & need) == need)
                s_surf_fmt = VK_FORMAT_R16G16B16A16_UNORM;
            else
                LOGE("16-bit render targets not supported; 8-bit\n");
        }
        {
            const char *e = getenv("RECOMP_GL_DXT");
            if (e && *e == '0')
                s_have_bc = 0;
        }
    }

    n = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(s_pd, &n, qf);
    for (s_qfam = 0; s_qfam < n; s_qfam++)
        if (qf[s_qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)
            break;
    if (s_qfam == n) {
        LOGE("no graphics queue\n");
        return 0;
    }

#if defined(__SWITCH__)
    {
        NWindow *win = nwindowGetDefault();
        VkViSurfaceCreateInfoNN sci = { VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN };
        nwindowSetDimensions(win, 1280, 720);
        sci.window = win;
        if (vkCreateViSurfaceNN(s_inst, &sci, NULL, &s_surface) != VK_SUCCESS) {
            LOGE("vkCreateViSurfaceNN failed\n");
            return 0;
        }
    }
#else
    if (!s_headless && !SDL_Vulkan_CreateSurface(s_win, s_inst, &s_surface)) {
        LOGE("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        s_headless = 1;
    }
#endif

    qci.queueFamilyIndex = s_qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    f13.dynamicRendering = VK_TRUE;
    fvi.vertexInputDynamicState = VK_TRUE;
    feds.extendedDynamicState = VK_TRUE;
    f13.pNext = &fvi;
    f2.pNext = &f13;
    f2.features.textureCompressionBC = s_have_bc ? VK_TRUE : VK_FALSE;
    f2.features.depthClamp = s_have_depth_clamp ? VK_TRUE : VK_FALSE;
    f2.features.samplerAnisotropy = s_aniso > 1.0f ? VK_TRUE : VK_FALSE;
    if (!s_headless)
        dext[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    dext[ndext++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    dext[ndext++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = ndext;
    dci.ppEnabledExtensionNames = dext;
    (void)feds;
    if (vkCreateDevice(s_pd, &dci, NULL, &s_dev) != VK_SUCCESS) {
        LOGE("vkCreateDevice failed (needs push descriptors, dynamic vertex input, Vulkan 1.3)\n");
        return 0;
    }
    vkGetDeviceQueue(s_dev, s_qfam, 0, &s_queue);
#define GET(p, name) p = (void *)vkGetDeviceProcAddr(s_dev, name); if (!p) { LOGE("missing %s\n", name); return 0; }
    GET(p_push_desc, "vkCmdPushDescriptorSetKHR");
    GET(p_vertex_input, "vkCmdSetVertexInputEXT");
    GET(p_begin_rendering, "vkCmdBeginRendering");
    GET(p_end_rendering, "vkCmdEndRendering");
    GET(p_cull_mode, "vkCmdSetCullMode");
    GET(p_front_face, "vkCmdSetFrontFace");
    GET(p_topology, "vkCmdSetPrimitiveTopology");
    GET(p_depth_test, "vkCmdSetDepthTestEnable");
    GET(p_depth_write, "vkCmdSetDepthWriteEnable");
    GET(p_depth_op, "vkCmdSetDepthCompareOp");
    GET(p_stencil_test, "vkCmdSetStencilTestEnable");
    GET(p_stencil_op, "vkCmdSetStencilOp");
#undef GET

    if (!s_headless && !create_swapchain()) {
        LOGE("swapchain creation failed; running headless\n");
        s_headless = 1;
    }

    {
        VkDescriptorSetLayoutBinding b[7];
        VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkPipelineCacheCreateInfo pci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        memset(b, 0, sizeof b);
        for (i = 0; i < 7; i++) {
            b[i].binding = i;
            b[i].descriptorCount = 1;
            b[i].descriptorType = i < 2 || i == 6 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                  : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            /* 6 (vertex constants) is read by per-pixel lighting too */
            b[i].stageFlags = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT
                            : i == 6 ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                                     : VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        lci.bindingCount = 7;
        lci.pBindings = b;
        if (vkCreateDescriptorSetLayout(s_dev, &lci, NULL, &s_dsl) != VK_SUCCESS)
            return 0;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s_dsl;
        if (vkCreatePipelineLayout(s_dev, &pli, NULL, &s_layout) != VK_SUCCESS)
            return 0;
        {
            char path[256];
            size_t n = 0;
            void *d = cache_path(path, sizeof path, "vkpipecache.bin") ? read_file(path, &n) : NULL;
            pci.initialDataSize = n;
            pci.pInitialData = d;
            if (vkCreatePipelineCache(s_dev, &pci, NULL, &s_pcache) != VK_SUCCESS) {
                pci.initialDataSize = 0;       /* another driver's or a damaged file */
                pci.pInitialData = NULL;
                vkCreatePipelineCache(s_dev, &pci, NULL, &s_pcache);
            }
            if (n)
                fprintf(stderr, "  [VK] pipeline cache: %u KB from %s\n", (unsigned)(n >> 10), path);
            free(d);
        }
    }

    for (i = 0; i < VK_FRAMES; i++) {
        Frame *f = &s_fr[i];
        VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        VkMemoryRequirements rq;
        cpi.queueFamilyIndex = s_qfam;
        vkCreateCommandPool(s_dev, &cpi, NULL, &f->pool);
        cai.commandPool = f->pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        vkAllocateCommandBuffers(s_dev, &cai, &f->cb);
        vkCreateFence(s_dev, &fci, NULL, &f->fence);
        vkCreateSemaphore(s_dev, &sci, NULL, &f->acquired);
        bci.size = RING_BYTES;
        bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (vkCreateBuffer(s_dev, &bci, NULL, &f->ring) != VK_SUCCESS)
            return 0;
        vkGetBufferMemoryRequirements(s_dev, f->ring, &rq);
        f->ring_mem = alloc_mem(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!f->ring_mem || vkBindBufferMemory(s_dev, f->ring, f->ring_mem, 0) != VK_SUCCESS ||
            vkMapMemory(s_dev, f->ring_mem, 0, RING_BYTES, 0, (void **)&f->ring_ptr) != VK_SUCCESS) {
            LOGE("frame ring allocation failed\n");
            return 0;
        }
    }
    s_fi = 0;
    frame_begin();
    if (!make_image(1, 1, VK_FORMAT_B8G8R8A8_UNORM,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &s_dummy_img, &s_dummy_view, &s_dummy_mem))
        return 0;
    clear_image_color(s_dummy_img, 0, 0, 0, 0);
    if (!make_image_n(1, 1, 6, VK_FORMAT_B8G8R8A8_UNORM,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, &s_dummy_cube_img, &s_dummy_cube_view,
                      &s_dummy_cube_mem))
        return 0;
    clear_image_color(s_dummy_cube_img, 0, 0, 0, 0);
    s_state = 1;
    fprintf(stderr, "  [VK] ready%s: BC %s, depth %s, depth clamp %s, UBO align %u,"
            " mips %s (bias %g), aniso %gx, FXAA %s, FSR %s, %s render targets\n",
            s_headless ? " (headless)" : "", s_have_bc ? "yes" : "no",
            s_depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8",
            s_have_depth_clamp ? "yes" : "no", (unsigned)s_ubo_align,
            s_mips ? "yes" : "no", s_lod_bias, s_aniso, fxaa_on() ? "on" : "off",
            fsr_on() ? "on" : "off",
            s_surf_fmt == VK_FORMAT_B8G8R8A8_UNORM ? "8-bit" : "16-bit");
    prewarm();
    return 1;
}

/* Submit what is recorded and wait for it, then keep recording in the same
 * frame (ring full). */
static void present_drain(void);
static void flush_frame_wait(void)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    present_drain();
    end_rendering();
    s_rt = NULL;
    vkEndCommandBuffer(s_cb);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cb;
    vkQueueSubmit(s_queue, 1, &si, s_f->fence);
    vkWaitForFences(s_dev, 1, &s_f->fence, VK_TRUE, UINT64_MAX);
    vkResetFences(s_dev, 1, &s_f->fence);
    garbage_free(s_f);
    s_f->ring_off = 0;
    vkResetCommandPool(s_dev, s_f->pool, 0);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_cb, &bi);
    s_cb_gen++;
    s_dyn_valid = 0;
    s_transfer_pending = 1;
}

/* ── Render state ─────────────────────────────────────────────────── */

static float byte_f(uint32_t v, int shift) { return (float)((v >> shift) & 0xFF) / 255.0f; }
static void argb_vec4(uint32_t v, float out[4])
{
    out[0] = byte_f(v, 16); out[1] = byte_f(v, 8);
    out[2] = byte_f(v, 0);  out[3] = byte_f(v, 24);
}

static VkCompareOp cmp_op(uint32_t v, uint32_t dflt)
{
    if (!v) v = dflt;
    if (v < 0x200 || v > 0x207) v = dflt;
    return (VkCompareOp)(v - 0x200);
}

static VkStencilOp stencil_op(uint32_t v)
{
    switch (v) {
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;         /* KEEP, and 0 (never set) */
    }
}

/* Dynamic state for a draw, set only when it changed. */
typedef struct {
    uint32_t cull, cullmode, front, topo;
    uint32_t dtest, dwrite, dop;
    uint32_t stest, sfail, szfail, spass, sop, smask, swrite, sref;
    uint32_t bcolor;
} DynState;
static DynState s_dyn;

static void apply_dynamic(const uint32_t *r, int has_depth, VkPrimitiveTopology topo)
{
    DynState d;
    memset(&d, 0, sizeof d);
    d.cull = r[0x308 / 4] != 0;
    d.cullmode = r[0x39C / 4];
    d.front = r[0x3A0 / 4];
    d.topo = (uint32_t)topo;
    d.dtest = has_depth && r[0x30C / 4];
    d.dwrite = has_depth && r[0x35C / 4];
    d.dop = r[0x354 / 4];
    d.stest = has_depth && r[0x32C / 4];
    if (d.stest) {
        d.sfail = r[0x370 / 4]; d.szfail = r[0x374 / 4]; d.spass = r[0x378 / 4];
        d.sop = r[0x364 / 4]; d.smask = r[0x36C / 4] & 0xFF; d.swrite = r[0x360 / 4] & 0xFF;
        d.sref = r[0x368 / 4] & 0xFF;
    }
    d.bcolor = r[0x34C / 4];
    if (s_dyn_valid && !memcmp(&d, &s_dyn, sizeof d))
        return;
    if (!s_dyn_valid || d.cull != s_dyn.cull || d.cullmode != s_dyn.cullmode) {
        VkCullModeFlags cm = VK_CULL_MODE_NONE;
        if (d.cull)
            cm = d.cullmode == 0x404 ? VK_CULL_MODE_FRONT_BIT
               : d.cullmode == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT;
        p_cull_mode(s_cb, cm);
    }
    if (!s_dyn_valid || d.front != s_dyn.front)
        /* NV2A winding is as seen on screen, rows top-first -- Vulkan's
         * framebuffer orientation, so CW is CW. nv2a_gl swaps because its
         * window y runs the other way. Swapped here too, every culled draw
         * (29 a frame in the main menu: headlight glass, grille) lost its
         * front faces and kept its back ones. */
        p_front_face(s_cb, d.front == 0x901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
    if (!s_dyn_valid || d.topo != s_dyn.topo)
        p_topology(s_cb, topo);
    if (!s_dyn_valid || d.dtest != s_dyn.dtest) p_depth_test(s_cb, d.dtest);
    if (!s_dyn_valid || d.dwrite != s_dyn.dwrite) p_depth_write(s_cb, d.dwrite);
    if (!s_dyn_valid || d.dop != s_dyn.dop) p_depth_op(s_cb, cmp_op(d.dop, 0x203));
    if (!s_dyn_valid || d.stest != s_dyn.stest) p_stencil_test(s_cb, d.stest);
    if (!s_dyn_valid || memcmp(&d.sfail, &s_dyn.sfail, 7 * sizeof(uint32_t))) {
        p_stencil_op(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_op(d.sfail), stencil_op(d.spass),
                     stencil_op(d.szfail), cmp_op(d.sop, 0x207));
        vkCmdSetStencilCompareMask(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.smask);
        vkCmdSetStencilWriteMask(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.swrite);
        vkCmdSetStencilReference(s_cb, VK_STENCIL_FACE_FRONT_AND_BACK, d.sref);
    }
    if (!s_dyn_valid || d.bcolor != s_dyn.bcolor) {
        float bc[4];
        argb_vec4(d.bcolor, bc);
        vkCmdSetBlendConstants(s_cb, bc);
    }
    s_dyn = d;
    s_dyn_valid = 1;
}

static void psh_key(const uint32_t *r, Nv2aPshKey *k)
{
    int i;
    memset(k, 0, sizeof *k);
    for (i = 0; i < 8; i++) {
        k->color_icw[i] = r[0xAC0 / 4 + i];
        k->color_ocw[i] = r[0x1E40 / 4 + i];
        k->alpha_icw[i] = r[0x260 / 4 + i];
        k->alpha_ocw[i] = r[0xAA0 / 4 + i];
    }
    k->control = r[0x1E60 / 4];
    k->final0 = r[0x288 / 4];
    k->final1 = r[0x28C / 4];
    k->shader_program = r[0x1E70 / 4];
    k->other_input = r[0x1E78 / 4];
}

static uint32_t zmax_of(const uint32_t *r)
{
    return (((r[0x208 / 4] >> 4) & 0xF) == 1) ? 0xFFFFu : 0xFFFFFFu;
}

/* NV097 primitive -> Vulkan topology and (possibly rewritten) indices. */
static uint32_t *s_prim_idx;
static size_t    s_prim_cap;

static int prim_indices(const Nv2aRawBatch *b, const uint32_t **idx, uint32_t *n,
                        VkPrimitiveTopology *topo, uint32_t *cls)
{
    uint32_t i, m = 0;
    *idx = b->indices;
    *n = b->index_count;
    switch (b->prim) {
    case 1: *topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return 1;
    case 2: *topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return 1;
    case 4: *topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return 1;
    case 5: *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return 1;
    case 6: case 9: *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return 1;
    case 7: case 10: *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; *cls = 2; return 1;
    case 3:                                      /* LINE_LOOP: strip + first */
    case 8: {                                    /* QUADS -> triangles */
        size_t need = b->prim == 3 ? (size_t)b->index_count + 1 : (size_t)b->index_count / 4 * 6;
        if (need > s_prim_cap) {
            free(s_prim_idx);
            s_prim_cap = need + 1024;
            s_prim_idx = (uint32_t *)malloc(s_prim_cap * 4);
        }
        if (!s_prim_idx) { *n = 0; return 0; }
        if (b->prim == 3) {
            if (!b->index_count) { *n = 0; return 0; }
            memcpy(s_prim_idx, b->indices, (size_t)b->index_count * 4);
            s_prim_idx[b->index_count] = b->indices[0];
            m = b->index_count + 1;
            *topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1;
        } else {
            for (i = 0; i + 3 < b->index_count; i += 4) {
                const uint32_t *q = b->indices + i;
                s_prim_idx[m++] = q[0]; s_prim_idx[m++] = q[1]; s_prim_idx[m++] = q[2];
                s_prim_idx[m++] = q[0]; s_prim_idx[m++] = q[2]; s_prim_idx[m++] = q[3];
            }
            *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2;
        }
        *idx = s_prim_idx;
        *n = m;
        return 1;
    }
    default:
        *n = 0;
        return 0;
    }
}

/* ── Vertices ─────────────────────────────────────────────────────── */

typedef struct { const uint8_t *lo, *hi; VkDeviceSize at; } VRun;

static uint32_t elem_bytes(uint32_t type, uint32_t size)
{
    switch (type) {
    case 0: return 4;
    case 2: return 4 * size;
    case 4: return size;
    default: return 2 * size;
    }
}

static uint32_t vertex_runs(const Nv2aRawBatch *b, uint16_t direct, VRun *run, int *of_run)
{
    uint32_t nv = b->vertex_count, nrun = 0, a, i;
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        const uint8_t *lo, *hi;
        if (!(direct & (1u << a)))
            continue;
        lo = (const uint8_t *)((uintptr_t)b->direct[a].ptr & ~(uintptr_t)3);
        hi = b->direct[a].ptr + (size_t)(nv - 1) * b->direct[a].stride
           + elem_bytes(b->direct[a].type, b->direct[a].size);
        for (i = 0; i < nrun; i++)
            if (lo <= run[i].hi && run[i].lo <= hi)
                break;
        if (i == nrun) {
            run[nrun].lo = lo;
            run[nrun].hi = hi;
            nrun++;
        } else {
            if (lo < run[i].lo) run[i].lo = lo;
            if (hi > run[i].hi) run[i].hi = hi;
        }
        of_run[a] = (int)i;
    }
    for (i = 0; i + 1 < nrun; ) {
        uint32_t j;
        for (j = i + 1; j < nrun; j++)
            if (run[j].lo <= run[i].hi && run[i].lo <= run[j].hi)
                break;
        if (j == nrun) { i++; continue; }
        if (run[j].lo < run[i].lo) run[i].lo = run[j].lo;
        if (run[j].hi > run[i].hi) run[i].hi = run[j].hi;
        for (a = 0; a < NV2A_RAW_ATTRS; a++) {
            if (!(direct & (1u << a)))
                continue;
            if (of_run[a] == (int)j) of_run[a] = (int)i;
            else if (of_run[a] == (int)(nrun - 1)) of_run[a] = (int)j;
        }
        run[j] = run[nrun - 1];
        nrun--;
    }
    return nrun;
}

/* The Vulkan vertex format of a direct attribute, or UNDEFINED when the
 * device cannot fetch it (then it is converted to float4 here). */
static VkFormat s_vfmt_cache[8][5];
static int      s_vfmt_known[8][5];

static VkFormat vertex_format(uint32_t type, uint32_t size)
{
    static const VkFormat f_float[5] = { 0, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT,
                                         VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT };
    static const VkFormat f_snorm16[5] = { 0, VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM,
                                           VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM };
    static const VkFormat f_unorm8[5] = { 0, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM,
                                          VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
    static const VkFormat f_sscaled16[5] = { 0, VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED,
                                             VK_FORMAT_R16G16B16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED };
    VkFormat f;
    if (size < 1 || size > 4 || type > 7)
        return VK_FORMAT_UNDEFINED;
    if (s_vfmt_known[type][size])
        return s_vfmt_cache[type][size];
    switch (type) {
    case 0: f = VK_FORMAT_B8G8R8A8_UNORM; break;
    case 1: f = f_snorm16[size]; break;
    case 2: f = f_float[size]; break;
    case 4: f = f_unorm8[size]; break;
    case 5: f = f_sscaled16[size]; break;
    default: f = VK_FORMAT_UNDEFINED; break;
    }
    if (f != VK_FORMAT_UNDEFINED) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_pd, f, &fp);
        if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
            if (s_trace)
                LOGE("vertex format %d (type %u size %u) not supported: converted\n", f, type, size);
            f = VK_FORMAT_UNDEFINED;
        }
    }
    s_vfmt_known[type][size] = 1;
    s_vfmt_cache[type][size] = f;
    return f;
}

/* One attribute of vertex v, as the NV2A reads it, into float4. */
static void attr_to_float4(const Nv2aRawBatch *b, uint32_t a, uint32_t v, float out[4])
{
    const uint8_t *p = b->direct[a].ptr + (size_t)v * b->direct[a].stride;
    uint32_t size = b->direct[a].size, c;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (b->direct[a].type) {
    case 0:                                          /* D3DCOLOR: B,G,R,A */
        out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; out[3] = p[3] / 255.0f;
        break;
    case 1:
        for (c = 0; c < size && c < 4; c++) {
            int16_t s; memcpy(&s, p + 2 * c, 2);
            out[c] = s / 32767.0f < -1.0f ? -1.0f : s / 32767.0f;
        }
        break;
    case 2:
        for (c = 0; c < size && c < 4; c++) memcpy(&out[c], p + 4 * c, 4);
        break;
    case 4:
        for (c = 0; c < size && c < 4; c++) out[c] = p[c] / 255.0f;
        break;
    default:
        for (c = 0; c < size && c < 4; c++) { int16_t s; memcpy(&s, p + 2 * c, 2); out[c] = (float)s; }
        break;
    }
}

static int upload_vertices(const Nv2aRawBatch *b)
{
    VRun run[NV2A_RAW_ATTRS];
    int of_run[NV2A_RAW_ATTRS];
    uint32_t slot[NV2A_RAW_ATTRS], np = 0, nrun, a, i, v;
    uint32_t nv = b->vertex_count;
    uint16_t direct = 0, conv, cdirect = 0;
    VkDeviceSize bytes = 0, pack_at, const_at, at;
    VkFormat fmt[NV2A_RAW_ATTRS];
    uint8_t *dst;
    VkVertexInputBindingDescription2EXT bind[NV2A_RAW_ATTRS];
    VkVertexInputAttributeDescription2EXT attr[NV2A_RAW_ATTRS];
    VkBuffer bufs[NV2A_RAW_ATTRS];
    VkDeviceSize offs[NV2A_RAW_ATTRS];
    void *map;

    if (!nv)
        return 0;
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        fmt[a] = VK_FORMAT_UNDEFINED;
        if (!(b->attr_direct & (1u << a)))
            continue;
        fmt[a] = vertex_format(b->direct[a].type, b->direct[a].size);
        if (fmt[a] != VK_FORMAT_UNDEFINED)
            direct |= (uint16_t)(1u << a);
        else
            cdirect |= (uint16_t)(1u << a);          /* direct data, converted here */
    }
    conv = b->attr_present & (uint16_t)~direct;
    nrun = vertex_runs(b, direct, run, of_run);
    for (i = 0; i < nrun; i++) {
        run[i].at = bytes;
        bytes += ((VkDeviceSize)(run[i].hi - run[i].lo) + 15) & ~(VkDeviceSize)15;
    }
    for (a = 0; a < NV2A_RAW_ATTRS; a++)
        if (conv & (1u << a))
            slot[np++] = a;
    pack_at = bytes;
    bytes += (VkDeviceSize)nv * np * 16;
    const_at = bytes;
    bytes += NV2A_RAW_ATTRS * 16;
    at = ring_alloc(bytes, 16, &map);
    dst = (uint8_t *)map;
    if (!dst)
        return 0;
    for (i = 0; i < nrun; i++)
        memcpy(dst + run[i].at, run[i].lo, (size_t)(run[i].hi - run[i].lo));
    if (np) {
        float *out = (float *)(dst + pack_at);
        for (v = 0; v < nv; v++)
            for (i = 0; i < np; i++) {
                float *o = out + ((size_t)v * np + i) * 4;
                if (cdirect & (1u << slot[i]))
                    attr_to_float4(b, slot[i], v, o);
                else
                    memcpy(o, b->attrs + ((size_t)v * NV2A_RAW_ATTRS + slot[i]) * 4, 16);
            }
    }
    memcpy(dst + const_at, b->attr_const, NV2A_RAW_ATTRS * 16);

    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        memset(&bind[a], 0, sizeof bind[a]);
        memset(&attr[a], 0, sizeof attr[a]);
        bind[a].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT;
        bind[a].binding = a;
        bind[a].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        bind[a].divisor = 1;
        attr[a].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT;
        attr[a].location = a;
        attr[a].binding = a;
        bufs[a] = s_f->ring;
        if (direct & (1u << a)) {
            bind[a].stride = b->direct[a].stride;
            attr[a].format = fmt[a];
            offs[a] = at + run[of_run[a]].at + (VkDeviceSize)(b->direct[a].ptr - run[of_run[a]].lo);
        } else if (conv & (1u << a)) {
            for (i = 0; i < np && slot[i] != a; i++) { }
            bind[a].stride = np * 16;
            attr[a].format = VK_FORMAT_R32G32B32A32_SFLOAT;
            offs[a] = at + pack_at + i * 16;
        } else {
            /* Absent: the title's SET_VERTEX_DATA* value, stride 0. */
            bind[a].stride = 0;
            attr[a].format = VK_FORMAT_R32G32B32A32_SFLOAT;
            offs[a] = at + const_at + a * 16;
        }
    }
    {
        /* Vertex input is dynamic state: re-send it only when it changed
         * (or the command buffer is new) -- consecutive draws of a mesh type
         * repeat it, and NVK re-validates all 16 bindings each time. */
        static VkVertexInputBindingDescription2EXT last_bind[NV2A_RAW_ATTRS];
        static VkVertexInputAttributeDescription2EXT last_attr[NV2A_RAW_ATTRS];
        static uint32_t last_gen;
        if (last_gen != s_cb_gen || memcmp(bind, last_bind, sizeof bind)
            || memcmp(attr, last_attr, sizeof attr)) {
            p_vertex_input(s_cb, NV2A_RAW_ATTRS, bind, NV2A_RAW_ATTRS, attr);
            memcpy(last_bind, bind, sizeof bind);
            memcpy(last_attr, attr, sizeof attr);
            last_gen = s_cb_gen;
        }
    }
    /* Eight at a time: Mesa's common entry point copies the arrays through
     * STACK_ARRAY, which mallocs above 8 elements (~3.6% of the executor
     * on the console in malloc/free). */
    vkCmdBindVertexBuffers(s_cb, 0, NV2A_RAW_ATTRS / 2, bufs, offs);
    vkCmdBindVertexBuffers(s_cb, NV2A_RAW_ATTRS / 2, NV2A_RAW_ATTRS - NV2A_RAW_ATTRS / 2,
                           bufs + NV2A_RAW_ATTRS / 2, offs + NV2A_RAW_ATTRS / 2);
    return 1;
}

/* ── Back end entry points ────────────────────────────────────────── */

/* std140 blocks (gl_vsh.c / gl_psh.c, Vulkan dialect). */
typedef struct {
    float surf[4];
    float m[16];
    float vpoff[4];
    float aa[2];
    int32_t xform;
    float snap_y;              /* nv2a_snap's offset for y; surf[3] is x's */
} VsBlock;

typedef struct {
    float tscale[4][4];          /* vec2 array: 16-byte elements */
    float c0[8][4], c1[8][4];
    float fc0[4], fc1[4];
    float fog[4];
    int32_t afunc;
    float aref;
    float pad[2];
} FsBlock;

/* ── Instancing ───────────────────────────────────────────────────────
 *
 * A quarter of a race frame's draws repeat the previous draw with only the
 * transform constants changed (NFSU2's drag start line: ~480 of ~1870) --
 * the same mesh at another matrix. Such a run becomes one instanced draw:
 * the first draw is recorded up to its vkCmdDrawIndexed, which is held
 * back (s_pend); every repeat only appends its 192 constants right behind
 * the previous set in the ring (binding 6, which the vertex shader indexes
 * by gl_InstanceIndex * 192); anything else -- another draw, a clear, a
 * flip -- first issues the held draw with the instance count. Instances
 * are drawn in order, so blending and depth come out as separate draws.
 *
 * "Repeat" means: no register changed since the held draw except the
 * constant and program upload windows and the per-draw methods (executor
 * dirty blocks, compared to a copy), the same program, vertex pointers,
 * formats and count, the same indices, absent-attribute values and
 * texture addresses, and no semaphore release or trap in between
 * (vtx_epoch: vertex bytes the title could have rewritten). Only vertex
 * programs (xform 2) whose attributes are all uploaded as stored.
 * RECOMP_VK_INSTANCE=0 turns it off. */
#define VK_INST_MAX   16                    /* gl_vsh.c: c[192 * 16] */
#define VK_CONST_SIZE (192 * 16)

/* ── Reusing uniforms and descriptors within a command buffer ─────────
 *
 * A draw's VsBlock/FsBlock and 192 constants often equal an earlier draw's
 * (the HUD, post-processing, passes over one object), so they are looked up
 * by their exact bytes among this command buffer's uploads and the earlier
 * ring offset is used again; descriptors are pushed only for the bindings
 * whose buffer, offset, view or sampler changed (push descriptors keep the
 * rest until another layout's push disturbs them: pp_pass). Less ring,
 * fewer NVK descriptor writes. RECOMP_VK_STATE_CACHE=0 off. */
#define UCACHE_BYTES 512
#define UCACHE_SLOTS 64
typedef struct {
    uint32_t     cb_gen, hash, bytes;
    VkDeviceSize at;
    uint8_t      v[UCACHE_BYTES];
} UCacheEnt;
static UCacheEnt s_ucache[UCACHE_SLOTS];
static int s_cache_on = -1;
static uint32_t s_st_uhit, s_st_umiss, s_st_chit, s_st_desc, s_st_desc_saved;
static uint32_t s_const_gen, s_const_cb_gen;
static VkDeviceSize s_const_at;
static uint8_t s_const_last[VK_CONST_SIZE];
static uint32_t s_desc_cb_gen;              /* 0: nothing pushed for s_layout yet */

static int cache_on(void)
{
    if (s_cache_on < 0) {
        const char *e = getenv("RECOMP_VK_STATE_CACHE");
        s_cache_on = !(e && *e == '0');
    }
    return s_cache_on;
}

/* `bytes` (<= UCACHE_BYTES) as a uniform block in this frame's ring. */
static int uniform_upload(const void *v, uint32_t bytes, VkDeviceSize *at)
{
    UCacheEnt *e = NULL;
    void *map;
    if (cache_on()) {
        const uint8_t *b = (const uint8_t *)v;
        uint32_t h = 2166136261u ^ bytes, i, w;
        for (i = 0; i + 4 <= bytes; i += 4) {
            memcpy(&w, b + i, 4);
            h = (h ^ w) * 16777619u;
        }
        e = &s_ucache[(h ^ (h >> 16)) & (UCACHE_SLOTS - 1)];
        if (e->cb_gen == s_cb_gen && e->hash == h && e->bytes == bytes && !memcmp(e->v, v, bytes)) {
            *at = e->at;
            s_st_uhit++;
            return 1;
        }
        e->hash = h;
    }
    *at = ring_alloc(bytes, s_ubo_align, &map);
    if (!map)
        return 0;
    memcpy(map, v, bytes);
    if (e) {
        memcpy(e->v, v, bytes);
        e->bytes = bytes;
        e->at = *at;
        e->cb_gen = s_cb_gen;               /* after ring_alloc: it may flush */
    }
    s_st_umiss++;
    return 1;
}

static void push_draw_descriptors(const VkWriteDescriptorSet wr[7])
{
    static VkDescriptorBufferInfo lb[7];
    static VkDescriptorImageInfo  li[7];
    VkWriteDescriptorSet out[7];
    uint32_t i, n = 0;
    if (!cache_on() || s_desc_cb_gen != s_cb_gen) {
        p_push_desc(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_layout, 0, 7, wr);
        for (i = 0; i < 7; i++) {
            if (wr[i].pBufferInfo) lb[i] = *wr[i].pBufferInfo;
            if (wr[i].pImageInfo) li[i] = *wr[i].pImageInfo;
        }
        s_desc_cb_gen = s_cb_gen;
        s_st_desc += 7;
        return;
    }
    for (i = 0; i < 7; i++) {
        if (wr[i].pBufferInfo) {
            const VkDescriptorBufferInfo *b = wr[i].pBufferInfo;
            if (lb[i].buffer == b->buffer && lb[i].offset == b->offset && lb[i].range == b->range)
                continue;
            lb[i] = *b;
        } else {
            const VkDescriptorImageInfo *m = wr[i].pImageInfo;
            if (li[i].sampler == m->sampler && li[i].imageView == m->imageView
                && li[i].imageLayout == m->imageLayout)
                continue;
            li[i] = *m;
        }
        out[n++] = wr[i];
    }
    if (n)
        p_push_desc(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_layout, 0, n, out);
    s_st_desc += n;
    s_st_desc_saved += 7 - n;
}

extern uint8_t *nv2a_pb_reg_dirty(void);
static uint32_t s_regs_seen[0x2000 / 4];    /* registers as of the last draw */

/* Did a register a draw depends on change since the last draw? */
static int regs_changed(const uint32_t *r)
{
    uint8_t *dirty = nv2a_pb_reg_dirty();
    uint32_t blk, w;
    int changed = 0;

    for (blk = 0; blk < 0x2000 / 64; blk++) {
        if (!dirty[blk])
            continue;
        dirty[blk] = 0;
        if (blk >= 0xB00 / 64 && blk < 0xC00 / 64)
            continue;                           /* program / constant uploads */
        for (w = blk * 16; w < blk * 16 + 16; w++) {
            uint32_t m = w * 4;
            if (r[w] == s_regs_seen[w])
                continue;
            s_regs_seen[w] = r[w];
            if (m == 0x0100 || m == 0x17FC || (m >= 0x1800 && m < 0x1820)
             || m == 0x1D6C || m == 0x1D70 || m == 0x1E9C || m == 0x1EA4)
                continue;                       /* NOP, BEGIN_END, draw data, semaphore, load slots */
            changed = 1;
        }
    }
    return changed;
}

static struct {
    int          on;                        /* a draw is held */
    uint32_t     n, count, max;             /* index count, instances so far, room */
    VkDeviceSize cat;                       /* first instance's constants */
    uint32_t     cb_gen;
    uint32_t     prim, vertex_count, index_count;
    uint16_t     attr_present, attr_direct;
    uint32_t     vp_prog_gen, attr_const_gen, vtx_epoch, color_va, zeta_va;
    uint32_t     tex_va[4], pal_va[4];
    float        aa_sx, aa_sy;
    Nv2aSurface  surface;
    struct { const uint8_t *ptr; uint32_t type, size, stride; } direct[NV2A_RAW_ATTRS];
    uint32_t    *idx;
    size_t       idx_cap;
} s_pend;
static int s_inst_on = -1, s_inst_alt;
static uint32_t s_st_draws, s_st_calls, s_st_inst;
static uint32_t s_st_self;      /* draws sampling their own render target */

static void pend_flush(void)
{
    if (!s_pend.on)
        return;
    s_pend.on = 0;
    if (s_pend.cb_gen != s_cb_gen)
        return;                                 /* cannot happen: flushes go first */
    vkCmdDrawIndexed(s_cb, s_pend.n, s_pend.count, 0, 0, 0);
    s_st_calls++;
}

static int pend_matches(const Nv2aRawBatch *b)
{
    uint32_t a;
    if (b->xform != 2 || b->prim != s_pend.prim || b->vertex_count != s_pend.vertex_count
     || b->index_count != s_pend.index_count || b->attr_present != s_pend.attr_present
     || b->attr_direct != s_pend.attr_direct || b->vp_prog_gen != s_pend.vp_prog_gen
     || b->attr_const_gen != s_pend.attr_const_gen || b->vtx_epoch != s_pend.vtx_epoch
     || b->color_va != s_pend.color_va || b->zeta_va != s_pend.zeta_va
     || b->aa_sx != s_pend.aa_sx || b->aa_sy != s_pend.aa_sy
     || memcmp(b->tex_va, s_pend.tex_va, sizeof s_pend.tex_va)
     || memcmp(b->pal_va, s_pend.pal_va, sizeof s_pend.pal_va)
     || memcmp(&b->surface, &s_pend.surface, sizeof s_pend.surface))
        return 0;
    for (a = 0; a < NV2A_RAW_ATTRS; a++)
        if ((b->attr_direct & (1u << a))
         && (b->direct[a].ptr != s_pend.direct[a].ptr || b->direct[a].type != s_pend.direct[a].type
          || b->direct[a].size != s_pend.direct[a].size || b->direct[a].stride != s_pend.direct[a].stride))
            return 0;
    return !memcmp(b->indices, s_pend.idx, (size_t)b->index_count * 4);
}

/* Can b be held as the first instance of a run? */
static int pend_eligible(const Nv2aRawBatch *b)
{
    uint32_t a;
    if (!s_inst_on || b->xform != 2 || (b->attr_present & ~b->attr_direct))
        return 0;
    for (a = 0; a < NV2A_RAW_ATTRS; a++)
        if ((b->attr_direct & (1u << a))
         && vertex_format(b->direct[a].type, b->direct[a].size) == VK_FORMAT_UNDEFINED)
            return 0;
    return 1;
}

static void pend_hold(const Nv2aRawBatch *b, uint32_t n, VkDeviceSize cat, uint32_t max)
{
    uint32_t a;
    s_pend.on = 1;
    s_pend.n = n;
    s_pend.count = 1;
    s_pend.max = max;
    s_pend.cat = cat;
    s_pend.cb_gen = s_cb_gen;
    s_pend.prim = b->prim;
    s_pend.vertex_count = b->vertex_count;
    s_pend.index_count = b->index_count;
    s_pend.attr_present = b->attr_present;
    s_pend.attr_direct = b->attr_direct;
    s_pend.vp_prog_gen = b->vp_prog_gen;
    s_pend.attr_const_gen = b->attr_const_gen;
    s_pend.vtx_epoch = b->vtx_epoch;
    s_pend.color_va = b->color_va;
    s_pend.zeta_va = b->zeta_va;
    s_pend.aa_sx = b->aa_sx;
    s_pend.aa_sy = b->aa_sy;
    s_pend.surface = b->surface;
    memcpy(s_pend.tex_va, b->tex_va, sizeof s_pend.tex_va);
    memcpy(s_pend.pal_va, b->pal_va, sizeof s_pend.pal_va);
    for (a = 0; a < NV2A_RAW_ATTRS; a++) {
        s_pend.direct[a].ptr = b->direct[a].ptr;
        s_pend.direct[a].type = b->direct[a].type;
        s_pend.direct[a].size = b->direct[a].size;
        s_pend.direct[a].stride = b->direct[a].stride;
    }
    if (b->index_count > s_pend.idx_cap) {
        free(s_pend.idx);
        s_pend.idx_cap = b->index_count + 1024;
        s_pend.idx = (uint32_t *)malloc(s_pend.idx_cap * 4);
        if (!s_pend.idx) {
            s_pend.idx_cap = 0;
            s_pend.on = 0;
            vkCmdDrawIndexed(s_cb, n, 1, 0, 0, 0);
            s_st_calls++;
            return;
        }
    }
    memcpy(s_pend.idx, b->indices, (size_t)b->index_count * 4);
}

/* One more instance of the held draw, when b is one; 0: draw it normally. */
static int pend_append(const Nv2aRawBatch *b, int changed)
{
    VkDeviceSize at;
    void *map;

    if (!s_pend.on)
        return 0;
    if (changed || s_pend.count >= s_pend.max || s_pend.cb_gen != s_cb_gen || !pend_matches(b))
        return 0;
    at = (s_f->ring_off + s_ubo_align - 1) & ~(s_ubo_align - 1);
    if (at != s_pend.cat + (VkDeviceSize)s_pend.count * VK_CONST_SIZE
     || at + VK_CONST_SIZE > RING_BYTES)
        return 0;
    at = ring_alloc(VK_CONST_SIZE, s_ubo_align, &map);
    if (!map)
        return 0;
    memcpy(map, b->vp_consts, VK_CONST_SIZE);
    s_const_gen = 0;                            /* the last constants are these now */
    s_pend.count++;
    s_st_inst++;
    return 1;
}

/* ── Neon underglow as a light (RECOMP_VK_NEON_LIGHT=1) ──────────────
 * NFSU2 draws a car's neon as a flat glow on the floor: a triangle fan of
 * 8 vertices under the car with program NEON_VP (the world's generic one),
 * additive (SRC_ALPHA, ONE), depth tested, colour per vertex (v1), glow
 * texture on stage 0. It lights nothing else. After that draw, one more
 * full-surface pass turns it into a light: every pixel's position comes
 * back from the depth buffer through the draw's own transform (screen =
 * (M v).xyz / w * c160 + c161, M = c96..c99) into the fan's frame, its
 * surface normal from the screen derivatives of that position, and it
 * gets the neon colour by distance to the tube rectangle (the fan's
 * footprint, shrunk) and by how much it faces the tubes -- the car's
 * sides, wheels, kerbs and walls light up; the floor (lit by the glow
 * already) and the car's top barely. The glow draw stays as it was.
 * RECOMP_VK_NEON_GAIN scales it (default 1.5). */
#define NEON_VP 0x91795FFD81E3A86Eull

static VkDescriptorSetLayout s_neon_dsl;
static VkPipelineLayout      s_neon_layout;
static VkPipeline            s_neon_pipe;
static VkSampler             s_neon_smp;
static int                   s_neon_bad;
static float                 s_neon_gain = -1.0f;
static float                 s_neon_floor;      /* floor glow strength (RECOMP_VK_NEON_FLOOR) */

/* Lights waiting for their scene to be complete (neon_flush). */
#define NEON_MAX 16
typedef struct {
    float pc[32];
    VkSurf *s;
    VkDepthBuf *d;
    VkImage simg, dimg;                 /* still the same images at the flush */
    VkDescriptorImageInfo glow;
} NeonLight;
static NeonLight s_neon_q[NEON_MAX];
static int       s_neon_n;

static const char s_neon_vs[] =               /* one full-surface triangle */
    "#version 450\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char s_neon_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D zb;\n"
    "layout(set = 0, binding = 1) uniform sampler2D glow;\n"
    "layout(push_constant) uniform P { mat4 F; vec4 ext; vec4 col; vec4 eye; vec4 fp; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 at(ivec2 q, out float z) {\n"
    "    q = clamp(q, ivec2(0), textureSize(zb, 0) - 1);\n"
    "    z = texelFetch(zb, q, 0).r;\n"
    "    vec4 h = pc.F * vec4(vec2(q) + 0.5, z, 1.0);\n"
    "    return h.xyz / h.w;\n"
    "}\n"
    "void main() {\n"
    "    ivec2 q = ivec2(gl_FragCoord.xy);\n"
    "    float z, zl, zr, zd, zu;\n"
    "    vec3 P = at(q, z);\n"
    /* the normal from the neighbour on the same surface (the one nearer in
     * depth) on each axis: quad derivatives mixed car and road at edges */
    "    vec3 Pl = at(q - ivec2(1, 0), zl), Pr = at(q + ivec2(1, 0), zr);\n"
    "    vec3 Pd = at(q - ivec2(0, 1), zd), Pu = at(q + ivec2(0, 1), zu);\n"
    "    vec3 dx = abs(zr - z) < abs(z - zl) ? Pr - P : P - Pl;\n"
    "    vec3 dy = abs(zu - z) < abs(z - zd) ? Pu - P : P - Pd;\n"
    "    vec3 N = cross(dx, dy);\n"
    "    float nl = length(N);\n"
    "    N = nl > 0.0 ? N / nl : vec3(0.0, 0.0, 1.0);\n"
    "    if (dot(N, pc.eye.xyz - P) < 0.0) N = -N;\n"
    "    vec3 Q = vec3(clamp(P.xy, -pc.ext.xy, pc.ext.xy), pc.col.a);\n"
    "    vec3 D = Q - P;\n"
    "    float d = length(D);\n"
    /* soft facing term; the road (facing up in the fan frame) is left to
     * the title's own glow decal: nothing from this light on it */
    "    float ndl = clamp((dot(N, D / max(d, 1e-4)) + 0.15) / 1.15, 0.0, 1.0);\n"
    "    ndl *= 1.0 - smoothstep(0.55, 0.85, N.z);\n"
    "    float r = d / pc.ext.z;\n"
    "    float att = smoothstep(pc.ext.w, pc.ext.w * 0.4, d) / (1.0 + r * r);\n"
    "    vec3 g = textureLod(glow, vec2(0.5), 20.0).rgb;\n"
    "    float sky = z >= 1.0 ? 0.0 : 1.0;\n"
    "    vec3 light = pc.col.rgb * max(g, vec3(0.25)) * att * ndl;\n"
    /* The floor glow in place of the title's decal (whose texture ends
     * abruptly): the footprint with soft edges all round, on up-facing
     * surfaces at floor height (fp.xy = footprint half extents, fp.z =
     * strength). Where the car hides the floor, P is on the car: none. */
    "    vec2 fq = abs(P.xy) / pc.fp.xy;\n"
    "    float shape = (1.0 - smoothstep(0.4, 1.0, fq.x)) * (1.0 - smoothstep(0.4, 1.0, fq.y));\n"
    "    float onfloor = (1.0 - smoothstep(0.08, 0.35, abs(P.z))) * smoothstep(0.55, 0.85, N.z);\n"
    "    vec3 gh = g / max(max(g.r, g.g), max(g.b, 1e-3));\n"   /* the texture's hue only */
    "    vec3 floorg = pc.col.rgb * pc.fp.z * gh * shape * onfloor;\n"
    "    o = vec4((light + floorg) * sky, 0.0);\n"
    "}\n";

/* Attribute a of gathered vertex v as float4 (stored or converted). */
static void neon_attr(const Nv2aRawBatch *b, uint32_t a, uint32_t v, float o[4])
{
    uint32_t k;
    o[0] = o[1] = o[2] = 0.0f;
    o[3] = 1.0f;
    if (b->attr_direct & (1u << a)) {
        const uint8_t *p = b->direct[a].ptr + (size_t)v * b->direct[a].stride;
        for (k = 0; k < b->direct[a].size && k < 4; k++) {
            switch (b->direct[a].type) {
            case 2: memcpy(&o[k], p + 4 * k, 4); break;
            case 0: o[k] = p[k == 3 ? 3 : 2 - k] / 255.0f; break;   /* B,G,R,A */
            case 4: o[k] = p[k] / 255.0f; break;
            case 1: { int16_t s; memcpy(&s, p + 2 * k, 2); o[k] = s / 32767.0f; } break;
            case 5: { int16_t s; memcpy(&s, p + 2 * k, 2); o[k] = (float)s; } break;
            }
        }
        return;
    }
    if (b->attrs)
        memcpy(o, b->attrs + ((size_t)v * NV2A_RAW_ATTRS + a) * 4, 16);
}

/* r = m^-1 (row-major 4x4); 0 when singular. */
static int neon_inv4(const double m[16], double r[16])
{
    double a[4][8];
    int i, j, k;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 8; j++)
            a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i);
    for (i = 0; i < 4; i++) {
        int p = i;
        for (k = i + 1; k < 4; k++)
            if (fabs(a[k][i]) > fabs(a[p][i])) p = k;
        if (fabs(a[p][i]) < 1e-12) return 0;
        if (p != i)
            for (j = 0; j < 8; j++) { double t = a[i][j]; a[i][j] = a[p][j]; a[p][j] = t; }
        for (j = 7; j >= i; j--) a[i][j] /= a[i][i];
        for (k = 0; k < 4; k++)
            if (k != i) {
                double f = a[k][i];
                for (j = i; j < 8; j++) a[k][j] -= f * a[i][j];
            }
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            r[i * 4 + j] = a[i][j + 4];
    return 1;
}

static void neon_mul4(const double a[16], const double b[16], double r[16])
{
    int i, j, k;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            double s = 0.0;
            for (k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
}

static VkPipeline neon_pipe(void)
{
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rci = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkShaderModule vs, fs;
    VkFormat fmt = s_surf_fmt;

    if (s_neon_pipe || s_neon_bad)
        return s_neon_pipe;
    {
        VkDescriptorSetLayoutBinding bd[2];
        VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128 };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        memset(bd, 0, sizeof bd);
        bd[0].binding = 0; bd[1].binding = 1;
        bd[0].descriptorCount = bd[1].descriptorCount = 1;
        bd[0].descriptorType = bd[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bd[0].stageFlags = bd[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        lci.bindingCount = 2;
        lci.pBindings = bd;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s_neon_dsl;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateDescriptorSetLayout(s_dev, &lci, NULL, &s_neon_dsl) != VK_SUCCESS ||
            vkCreatePipelineLayout(s_dev, &pli, NULL, &s_neon_layout) != VK_SUCCESS ||
            vkCreateSampler(s_dev, &sci, NULL, &s_neon_smp) != VK_SUCCESS) {
            s_neon_bad = 1;
            return VK_NULL_HANDLE;
        }
    }
    vs = compile(GLSLANG_STAGE_VERTEX, s_neon_vs);
    fs = compile(GLSLANG_STAGE_FRAGMENT, s_neon_fs);
    if (vs && fs) {
        memset(st, 0, sizeof st);
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs;
        st[1].pName = "main";
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        vp.viewportCount = vp.scissorCount = 1;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&ba, 0, sizeof ba);
        ba.blendEnable = VK_TRUE;               /* additive, colour only */
        ba.srcColorBlendFactor = ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
        ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                            VK_COLOR_COMPONENT_B_BIT;
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &fmt;
        ci.pNext = &rci;
        ci.stageCount = 2;
        ci.pStages = st;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy;
        ci.layout = s_neon_layout;
        if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &ci, NULL, &s_neon_pipe) != VK_SUCCESS)
            s_neon_pipe = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(s_dev, vs, NULL);
    if (fs) vkDestroyShaderModule(s_dev, fs, NULL);
    if (!s_neon_pipe) {
        LOGE("neon light pipeline failed; off\n");
        s_neon_bad = 1;
    }
    return s_neon_pipe;
}

/* Neon statistics, logged every ~10 s while the light is on: lights run,
 * and the additive depth-tested draws without z write that are not taken
 * (program, primitive, vertex count) -- what a neon looks like elsewhere. */
static uint32_t s_neon_runs, s_neon_small;
static struct { uint64_t vp; uint32_t prim, nv, count; } s_neon_cand[8];

static void neon_stats(void)
{
    static uint32_t last;
    int i;
    if (s_frame - last < 600)
        return;
    last = s_frame;
    fprintf(stderr, "  [VK] neon: %u lights in 600 frames (%u fans in small targets left alone); "
            "other additive draws:", s_neon_runs, s_neon_small);
    for (i = 0; i < 8 && s_neon_cand[i].count; i++)
        fprintf(stderr, " %016llX prim %u n %u x%u;", (unsigned long long)s_neon_cand[i].vp,
                s_neon_cand[i].prim, s_neon_cand[i].nv, s_neon_cand[i].count);
    fprintf(stderr, "\n");
    s_neon_runs = s_neon_small = 0;
    memset(s_neon_cand, 0, sizeof s_neon_cand);
}

/* d's depth aspect as a view for sampling (the image needs SAMPLED usage:
 * depth_get gives it when a pass that reads depth is on); 0 = none. */
static int depth_zview(VkDepthBuf *d)
{
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    if (d->zview)
        return 1;
    vi.image = d->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = s_depth_fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(s_dev, &vi, NULL, &d->zview) != VK_SUCCESS) {
        d->zview = VK_NULL_HANDLE;
        return 0;
    }
    return 1;
}

/* A neon floor glow: see above. */
static int neon_is(const Nv2aRawBatch *b, const uint32_t *r)
{
    int add;
    if (!neon_on() || s_neon_bad || b->xform != 2)
        return 0;
    add = r[0x304 / 4] && r[0x344 / 4] == 0x302 && r[0x348 / 4] == 0x1
       && r[0x30C / 4] && !r[0x35C / 4];
    if (!add)
        return 0;
    if (b->prim == 6 && b->vertex_count == 8 && prog_hash(b) == NEON_VP)
        return 1;
    {
        uint64_t vp = prog_hash(b);
        int i;
        for (i = 0; i < 8; i++) {
            if (!s_neon_cand[i].count) {
                s_neon_cand[i].vp = vp;
                s_neon_cand[i].prim = b->prim;
                s_neon_cand[i].nv = b->vertex_count;
            }
            if (s_neon_cand[i].vp == vp && s_neon_cand[i].prim == b->prim &&
                s_neon_cand[i].nv == b->vertex_count) {
                s_neon_cand[i].count++;
                break;
            }
        }
    }
    return 0;
}

/* The light pass for neon draw b, just recorded into s (depth d); glow =
 * its stage-0 texture. Outside rendering afterwards. 0 = not drawn. */
static int neon_light(const Nv2aRawBatch *b, VkSurf *s, VkDepthBuf *d,
                      const VkDescriptorImageInfo *glow)
{
    const float (*c)[4] = b->vp_consts;
    double M[16], Mi[16], A[16], L[16], T[16], F[16];
    double C[3] = { 0, 0, 0 }, n[3] = { 0, 0, 0 }, u[3], v[3];
    double eye[3], pts[8][3], col[4] = { 0, 0, 0, 0 };
    double ha = 0, hb = 0, th, zmax;
    float pc[32];
    uint32_t i, j;
    VkPipeline pipe;

    /* Only in the picture itself: the title also draws the fans into its
     * 320x240 road reflection, and a light there came back on the wet
     * asphalt, smeared and moving with the camera. Small targets keep the
     * title's own decal. */
    if (s->w < 640 || s->h < 480) {
        s_neon_small++;
        return 0;
    }
    if (!d || !d->image || !glow->imageView || !(pipe = neon_pipe()))
        return 0;
    if (s_neon_gain < 0.0f) {
        const char *e = getenv("RECOMP_VK_NEON_GAIN");
        s_neon_gain = e && *e ? (float)atof(e) : 1.5f;
        e = getenv("RECOMP_VK_NEON_FLOOR");
        s_neon_floor = e && *e ? (float)atof(e) : 2.4f;
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            M[i * 4 + j] = c[96 + i][j];
    if (!neon_inv4(M, Mi) || c[160][0] == 0.0f || c[160][1] == 0.0f || c[160][2] == 0.0f)
        return 0;

    /* The fan: footprint (plane, axes, half extents) and colour. */
    for (i = 0; i < 8; i++) {
        float p[4], k[4];
        neon_attr(b, 0, i, p);
        neon_attr(b, 1, i, k);
        for (j = 0; j < 3; j++) { pts[i][j] = p[j]; C[j] += p[j] / 8.0; }
        for (j = 0; j < 4; j++) col[j] += k[j] / 8.0;
    }
    for (i = 0; i < 8; i++) {                   /* Newell's normal */
        const double *p = pts[i], *q = pts[(i + 1) % 8];
        n[0] += (p[1] - q[1]) * (p[2] + q[2]);
        n[1] += (p[2] - q[2]) * (p[0] + q[0]);
        n[2] += (p[0] - q[0]) * (p[1] + q[1]);
    }
    th = sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (th < 1e-9)
        return 0;
    for (j = 0; j < 3; j++) n[j] /= th;
    {   /* the eye (M maps it to x = y = w = 0) on the normal's side */
        double w = Mi[3 * 4 + 2];
        if (fabs(w) > 1e-12) {
            for (j = 0; j < 3; j++) eye[j] = Mi[j * 4 + 2] / w;
            if ((eye[0] - C[0]) * n[0] + (eye[1] - C[1]) * n[1] + (eye[2] - C[2]) * n[2] < 0.0)
                for (j = 0; j < 3; j++) n[j] = -n[j];
        } else {
            for (j = 0; j < 3; j++) eye[j] = C[j] + n[j] * 100.0;
        }
    }
    {
        /* The rectangle's axes are the car's own: the fan is in the car's
         * frame, so the two object axes across the normal. (A principal
         * axis of the 8 points flipped by 90 degrees between frames on the
         * nearly square middle fan: the light jumped.) */
        int k = fabs(n[0]) >= fabs(n[1]) && fabs(n[0]) >= fabs(n[2]) ? 0
              : fabs(n[1]) >= fabs(n[2]) ? 1 : 2;
        double t[3] = { 0, 0, 0 }, dn, l;
        t[(k + 1) % 3] = 1.0;
        dn = t[0] * n[0] + t[1] * n[1] + t[2] * n[2];
        for (j = 0; j < 3; j++) u[j] = t[j] - n[j] * dn;
        l = sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        for (j = 0; j < 3; j++) u[j] /= l;
        v[0] = n[1] * u[2] - n[2] * u[1];
        v[1] = n[2] * u[0] - n[0] * u[2];
        v[2] = n[0] * u[1] - n[1] * u[0];
    }
    for (i = 0; i < 8; i++) {
        double x = 0, y = 0;
        for (j = 0; j < 3; j++) {
            x += (pts[i][j] - C[j]) * u[j];
            y += (pts[i][j] - C[j]) * v[j];
        }
        if (fabs(x) > ha) ha = fabs(x);
        if (fabs(y) > hb) hb = fabs(y);
    }
    if (ha < 1e-6 || hb < 1e-6)
        return 0;
    if (hb > ha) { double t = ha; ha = hb; hb = t; }     /* only the sizes matter below */

    /* (fragment x, y, depth, 1) -> the program's oPos after the divide
     * (stored pixels -> title pixels -> /aa; depth * zmax) -> the clip
     * position over w (undo c160/c161) -> object (M^-1) -> fan frame. */
    zmax = zmax_of(b->regs);
    memset(A, 0, sizeof A);
    A[0]  = (double)s->w / s->pw / (b->aa_sx > 0 ? b->aa_sx : 1.0f) / c[160][0];
    A[3]  = -c[161][0] / c[160][0];
    A[5]  = (double)s->h / s->ph / (b->aa_sy > 0 ? b->aa_sy : 1.0f) / c[160][1];
    A[7]  = -c[161][1] / c[160][1];
    A[10] = zmax / c[160][2];
    A[11] = -c[161][2] / c[160][2];
    A[15] = 1.0;
    memset(L, 0, sizeof L);
    for (j = 0; j < 3; j++) { L[0 + j] = u[j]; L[4 + j] = v[j]; L[8 + j] = n[j]; }
    L[3]  = -(u[0] * C[0] + u[1] * C[1] + u[2] * C[2]);
    L[7]  = -(v[0] * C[0] + v[1] * C[1] + v[2] * C[2]);
    L[11] = -(n[0] * C[0] + n[1] * C[1] + n[2] * C[2]);
    L[15] = 1.0;
    neon_mul4(Mi, A, T);
    neon_mul4(L, T, F);
    for (i = 0; i < 4; i++)                     /* GLSL mat4: column-major */
        for (j = 0; j < 4; j++)
            pc[j * 4 + i] = (float)F[i * 4 + j];
    {
        double ex[3];
        for (j = 0; j < 3; j++) ex[j] = eye[j] - C[j];
        /* the footprint's own axes again (ha/hb may have swapped) */
        double fx = 0, fy = 0;
        for (i = 0; i < 8; i++) {
            double x = 0, y = 0;
            for (j = 0; j < 3; j++) {
                x += (pts[i][j] - C[j]) * u[j];
                y += (pts[i][j] - C[j]) * v[j];
            }
            if (fabs(x) > fx) fx = fabs(x);
            if (fabs(y) > fy) fy = fabs(y);
        }
        /* Sizes from the long side: a car's neon fans are long strips
         * (NFSU2: 5.6 x 0.7 in its units, about metres), the short side
         * says little about how far the light carries. */
        pc[16] = (float)(fx * 0.55);            /* tube half extents */
        pc[17] = (float)(fy * 0.55);
        pc[18] = (float)(ha * 0.25);            /* falloff */
        pc[19] = (float)(ha * 0.75);            /* reach */
        pc[20] = (float)(col[0] * s_neon_gain);
        pc[21] = (float)(col[1] * s_neon_gain);
        pc[22] = (float)(col[2] * s_neon_gain);
        pc[23] = (float)(ha * 0.05);            /* tube height */
        pc[24] = (float)(ex[0] * u[0] + ex[1] * u[1] + ex[2] * u[2]);
        pc[25] = (float)(ex[0] * v[0] + ex[1] * v[1] + ex[2] * v[2]);
        pc[26] = (float)(ex[0] * n[0] + ex[1] * n[1] + ex[2] * n[2]);
        pc[27] = 1.0f;
        /* the floor glow: footprint, and its strength (x1.6 matched the
         * decal's centre but was too dark on asphalt on the Deck), without
         * the light's gain */
        pc[28] = (float)fx;
        pc[29] = (float)fy;
        pc[30] = (float)(s_neon_floor / (s_neon_gain > 0.0f ? s_neon_gain : 1.0f));
        pc[31] = 0.0f;
    }
    {
        static unsigned logged;
        if (logged++ < 3) {
            /* the fan's own vertex 0 through F's inverse path, as a check:
             * project it with M like the program, then back with F */
            float p0[4];
            double cl[4], fx_, fy_, fz_, h4[4];
            neon_attr(b, 0, 0, p0);
            for (i = 0; i < 4; i++)
                cl[i] = M[i * 4 + 0] * p0[0] + M[i * 4 + 1] * p0[1] + M[i * 4 + 2] * p0[2] + M[i * 4 + 3];
            fx_ = (cl[0] / cl[3] * c[160][0] + c[161][0]) * (b->aa_sx > 0 ? b->aa_sx : 1.0f) * s->pw / s->w;
            fy_ = (cl[1] / cl[3] * c[160][1] + c[161][1]) * (b->aa_sy > 0 ? b->aa_sy : 1.0f) * s->ph / s->h;
            fz_ = (cl[2] / cl[3] * c[160][2] + c[161][2]) / zmax;
            for (i = 0; i < 4; i++)
                h4[i] = F[i * 4] * fx_ + F[i * 4 + 1] * fy_ + F[i * 4 + 2] * fz_ + F[i * 4 + 3];
            LOGE("neon light (%ux%u): footprint %.3g x %.3g, tubes %.3g x %.3g, colour %.2f %.2f %.2f, "
                 "eye (%.3g %.3g %.3g); vertex 0 at pixel %.1f %.1f depth %.4f -> fan frame "
                 "(%.3g %.3g %.3g)\n", s->w, s->h, ha, hb, pc[16], pc[17], col[0], col[1], col[2],
                 pc[24], pc[25], pc[26], fx_, fy_, fz_,
                 h4[0] / h4[3], h4[1] / h4[3], h4[2] / h4[3]);
        }
    }

    if (s_neon_n == NEON_MAX)
        return 0;
    {
        NeonLight *q = &s_neon_q[s_neon_n++];
        s_neon_runs++;
        memcpy(q->pc, pc, sizeof pc);
        q->s = s;
        q->d = d;
        q->simg = s->image;
        q->dimg = d->image;
        q->glow = *glow;
    }
    (void)pipe;
    return 1;
}

/* Runs the queued neon lights. The neon draws come in the middle of the
 * scene: in the open world the road, kerbs and other cars around them are
 * often drawn later (distance-sorted, a different order every frame), so a
 * light run right away lit whatever was in the depth buffer by then and
 * blinked. They run once the scene in their target is complete: before the
 * first draw into another target or without depth test on it (the glow
 * copies, the HUD), before a clear, and at the flip. */
static void neon_flush(void)
{
    VkPipeline pipe = neon_pipe();
    int k;

    if (!s_neon_n)
        return;
    pend_flush();
    end_rendering();
    s_rt = NULL;
    s_rt_depth = NULL;
    barrier_all();                              /* depth written -> sampled */
    for (k = 0; k < s_neon_n && pipe; k++) {
        NeonLight *q = &s_neon_q[k];
        VkSurf *s = q->s;
        VkDepthBuf *d = q->d;
        uint32_t i;
        if (s->image != q->simg || d->image != q->dimg)
            continue;                           /* rebuilt since: skip */
        if (!depth_zview(d))
            continue;
        VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
        VkViewport vpt = { 0.0f, 0.0f, (float)s->pw, (float)s->ph, 0.0f, 1.0f };
        VkRect2D sc = { { 0, 0 }, { s->pw, s->ph } };
        VkDescriptorImageInfo ii[2];
        VkWriteDescriptorSet wr[2];
        ca.imageView = s->view;
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.renderArea = sc;
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        p_begin_rendering(s_cb, &ri);
        vkCmdBindPipeline(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdSetViewport(s_cb, 0, 1, &vpt);
        vkCmdSetScissor(s_cb, 0, 1, &sc);
        ii[0].sampler = s_neon_smp;
        ii[0].imageView = d->zview;
        ii[0].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ii[1] = q->glow;
        memset(wr, 0, sizeof wr);
        for (i = 0; i < 2; i++) {
            wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wr[i].dstBinding = i;
            wr[i].descriptorCount = 1;
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[i].pImageInfo = &ii[i];
        }
        p_push_desc(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_neon_layout, 0, 2, wr);
        vkCmdPushConstants(s_cb, s_neon_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128, q->pc);
        vkCmdDraw(s_cb, 3, 1, 0, 0);
        p_end_rendering(s_cb);
        s->dirty = 1;
        s->gen++;
    }
    s_neon_n = 0;
    /* Everything the draws cache per command buffer is disturbed. */
    s_dyn_valid = 0;
    s_desc_cb_gen = 0;
    s_cb_gen++;
    s_transfer_pending = 1;                     /* next pass: full barrier */
}

/* ── Soft light volumes (RECOMP_VK_SOFT_VOLUMES=1) ───────────────────
 * NFSU2's street-light cones are open meshes drawn additively (SRC_ALPHA,
 * ONE) with the world program (NEON_VP), depth tested, no z write: hard
 * edges along their sides and where they cut into walls and the road. Such
 * a draw goes into a scratch image instead (same pipeline, same depth test)
 * and is added to the surface blurred, so every edge of the light -- its
 * own and the ones the scene's depth cuts into it -- is soft. Recognised
 * by shape (soft_draw): a cone or frustum, 1..30 units, triangle list, on a
 * surface of 640x480 or more; the lamps' star flares, flat decals, the neon
 * glow and the sky stay as they are. (Fading by the volume's thickness
 * along the view ray, then by how edge-on its surface is, were tried
 * first: the outer cone is a single half shell, so the first erased it, and
 * the low-poly tilted cones never come out edge-on, so the second did
 * nothing.) RECOMP_VK_SOFT_K: blur radius, x 5% of the cone's size on
 * screen (default 1). */
#define SOFT_MAXV 768

static struct {
    uint32_t pw, ph;
    VkImage cimg;
    VkImageView cview;
    VkDeviceMemory cmem;
} s_soft_img;
static VkDescriptorSetLayout s_soft_dsl;
static VkPipelineLayout      s_soft_layout;
static VkPipeline            s_soft_pipe;
static VkSampler             s_soft_smp;
static int                   s_soft_bad;
static float                 s_soft_k = -1.0f;
static uint32_t              s_soft_runs;
static int                   s_soft_pause;      /* debug file: "nosoft" */
static uint32_t              s_soft_log_frame = ~0u; /* debug file: "log" */
static uint32_t              s_soft_maxn = 96;  /* most indices of a volume */
static float                 s_soft_minext = 1.0f; /* smallest extent of a volume */
static float                 s_soft_mid = 1.5f; /* x the tolerance for rings in between (1.5: street-lamp beams 81C3F980 have a ring 0.3 x radius off; star flares 0.7) */

/* r.x = radius in stored pixels, r.yz = 1 / image size. A Vogel disc of
 * 32 bilinear taps, Gaussian weights. */
static const char s_soft_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D cimg;\n"
    "layout(push_constant) uniform P { vec4 r; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "    vec3 s = vec3(0.0);\n"
    "    float ws = 0.0;\n"
    "    for (int i = 0; i < 32; i++) {\n"
    "        float t = (float(i) + 0.5) / 32.0;\n"
    "        float a = float(i) * 2.3999632;\n"
    "        vec2 d = vec2(cos(a), sin(a)) * sqrt(t) * pc.r.x;\n"
    "        float w = exp(-2.0 * t);\n"
    "        s += textureLod(cimg, (gl_FragCoord.xy + d) * pc.r.yz, 0.0).rgb * w;\n"
    "        ws += w;\n"
    "    }\n"
    "    o = vec4(s / ws, 0.0);\n"
    "}\n";

static int soft_pipes(void)
{
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rci = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkShaderModule vs, fs;
    VkFormat fmt = s_surf_fmt;

    if (s_soft_pipe || s_soft_bad)
        return s_soft_pipe != VK_NULL_HANDLE;
    {
        VkDescriptorSetLayoutBinding bd;
        VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        memset(&bd, 0, sizeof bd);
        bd.descriptorCount = 1;
        bd.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bd.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        lci.bindingCount = 1;
        lci.pBindings = &bd;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s_soft_dsl;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateDescriptorSetLayout(s_dev, &lci, NULL, &s_soft_dsl) != VK_SUCCESS ||
            vkCreatePipelineLayout(s_dev, &pli, NULL, &s_soft_layout) != VK_SUCCESS ||
            vkCreateSampler(s_dev, &sci, NULL, &s_soft_smp) != VK_SUCCESS) {
            LOGE("soft volumes: layouts failed; off\n");
            s_soft_bad = 1;
            return 0;
        }
    }
    vs = compile(GLSLANG_STAGE_VERTEX, s_neon_vs);
    fs = compile(GLSLANG_STAGE_FRAGMENT, s_soft_fs);
    if (vs && fs) {
        memset(st, 0, sizeof st);
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs;
        st[1].pName = "main";
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        vp.viewportCount = vp.scissorCount = 1;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&ba, 0, sizeof ba);
        ba.blendEnable = VK_TRUE;               /* additive, colour only */
        ba.srcColorBlendFactor = ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
        ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                            VK_COLOR_COMPONENT_B_BIT;
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &fmt;
        ci.pNext = &rci;
        ci.stageCount = 2;
        ci.pStages = st;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy;
        ci.layout = s_soft_layout;
        if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &ci, NULL, &s_soft_pipe) != VK_SUCCESS)
            s_soft_pipe = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(s_dev, vs, NULL);
    if (fs) vkDestroyShaderModule(s_dev, fs, NULL);
    if (!s_soft_pipe) {
        LOGE("soft volumes: pipeline failed; off\n");
        s_soft_bad = 1;
        return 0;
    }
    return 1;
}

/* The draw's state says "maybe a light volume" (checked before instancing
 * can hold or merge it; the shape is checked in soft_draw). */
static int soft_is(const Nv2aRawBatch *b, const uint32_t *r)
{
    if (!soft_on() || s_soft_bad || s_soft_pause || b->xform != 2 || b->prim != 5 || b->vertex_count < 4)
        return 0;
    return r[0x304 / 4] && r[0x344 / 4] == 0x302 && r[0x348 / 4] == 0x1
        && r[0x30C / 4] && !r[0x35C / 4] && prog_hash(b) == NEON_VP;
}

/* The scratch image at the surface's stored size. */
static int soft_image(uint32_t pw, uint32_t ph)
{
    if (s_soft_img.cimg && s_soft_img.pw == pw && s_soft_img.ph == ph)
        return 1;
    if (s_soft_img.cimg)
        garbage_add(s_soft_img.cimg, s_soft_img.cview, s_soft_img.cmem);
    memset(&s_soft_img, 0, sizeof s_soft_img);
    if (!make_image(pw, ph, s_surf_fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, &s_soft_img.cimg, &s_soft_img.cview, &s_soft_img.cmem))
        return 0;
    s_soft_img.pw = pw;
    s_soft_img.ph = ph;
    return 1;
}

static void soft_pass(VkImageView view, uint32_t pw, uint32_t ph, VkDepthBuf *d)
{
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    ca.imageView = view;
    ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = pw;
    ri.renderArea.extent.height = ph;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (d) {
        da.imageView = d->view;
        da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pDepthAttachment = &da;
        ri.pStencilAttachment = &da;
    }
    p_begin_rendering(s_cb, &ri);
}

/* Is the triangle list v (n vertices, xyzw) a cone or frustum? Along one
 * object axis the vertices sit at either end, one end's ring clearly wider
 * than the other, and any in between (some lamps have a middle ring) on the
 * straight surface from one ring to the other. */
static int soft_cone(const Nv2aRawBatch *b, const float *v, uint32_t n,
                     const double lo[3], const double hi[3])
{
    uint32_t i, j;
    for (j = 0; j < 3; j++) {
        double e = hi[j] - lo[j], cen[2][2] = { { 0, 0 }, { 0, 0 } }, rad[2] = { 0, 0 };
        double off = 0, rmax, rmin;
        uint32_t cnt[2] = { 0, 0 }, mid = 0, a1 = (j + 1) % 3, a2 = (j + 2) % 3, k;
        if (e < s_soft_minext)
            continue;
        for (k = 0; k < 2; k++)
            for (i = 0; i < n; i++) {
                double t = (v[i * 4 + j] - lo[j]) / e;
                int end = t < 0.15 ? 0 : t > 0.85 ? 1 : -1;
                if (end < 0) {
                    mid += !k;
                } else if (!k) {
                    cen[end][0] += v[i * 4 + a1];
                    cen[end][1] += v[i * 4 + a2];
                    cnt[end]++;
                } else {
                    double dx = v[i * 4 + a1] - cen[end][0] / cnt[end];
                    double dy = v[i * 4 + a2] - cen[end][1] / cnt[end];
                    double r = sqrt(dx * dx + dy * dy);
                    if (r > rad[end]) rad[end] = r;
                }
            }
        if (!cnt[0] || !cnt[1])
            continue;
        rmax = rad[0] > rad[1] ? rad[0] : rad[1];
        rmin = rad[0] < rad[1] ? rad[0] : rad[1];
        if (rmax < 1.6 * rmin + 0.05 * e)
            continue;
        for (i = 0; i < n; i++) {
            double t = (v[i * 4 + j] - lo[j]) / e, cx, cy, dx, dy, r;
            if (t < 0.15 || t > 0.85) continue;
            cx = cen[0][0] / cnt[0] + (cen[1][0] / cnt[1] - cen[0][0] / cnt[0]) * t;
            cy = cen[0][1] / cnt[0] + (cen[1][1] / cnt[1] - cen[0][1] / cnt[0]) * t;
            dx = v[i * 4 + a1] - cx;
            dy = v[i * 4 + a2] - cy;
            r = sqrt(dx * dx + dy * dy) - (rad[0] + (rad[1] - rad[0]) * t);
            if (fabs(r) > off) off = fabs(r);
        }
        if (s_soft_log_frame == s_frame)
            LOGE("soft candidate tex %08X n %u axis %u: ends %u/%u, between %u (off the surface "
                 "by %.3g), radii %.3g/%.3g, length %.3g\n", b->tex_va[0], n, j, cnt[0], cnt[1],
                 mid, off, rad[0], rad[1], e);
        if (off <= 0.25 * rmax * s_soft_mid)
            return 1;
    }
    return 0;
}

/* Draws b (pipeline, descriptors, buffers and dynamic state already set up
 * for it on s/d; idx/n its triangle list) as a soft volume. 0 = not one:
 * the caller draws it as it is. Leaves rendering ended. */
static int soft_draw(const Nv2aRawBatch *b, VkSurf *s, VkDepthBuf *d, const uint32_t *idx, uint32_t n)
{
    const float (*c)[4] = b->vp_consts;
    double lo[3] = { 1e30, 1e30, 1e30 }, hi[3] = { -1e30, -1e30, -1e30 }, ext_min, ext_max, rad;
    double M[16], kx, ky;
    float pc[4], *v;
    int x0, y0, x1, y1, full = 0, r;
    uint32_t i, j;
    VkClearAttachment cl;
    VkClearRect cr;

    if (s->w < 640 || s->h < 480 || !d || n < 12 || n > SOFT_MAXV || n > s_soft_maxn || n % 3
        || !soft_pipes())
        return 0;
    if (s_soft_k < 0.0f) {
        const char *e = getenv("RECOMP_VK_SOFT_K");
        s_soft_k = e && *e ? (float)atof(e) : 1.0f;
    }
    if (!(v = (float *)malloc((size_t)n * 4 * sizeof(float))))
        return 0;
    for (i = 0; i < n; i++) {
        float p[4];
        neon_attr(b, 0, idx[i], p);
        for (j = 0; j < 3; j++) {
            v[i * 4 + j] = p[j];
            if (p[j] < lo[j]) lo[j] = p[j];
            if (p[j] > hi[j]) hi[j] = p[j];
        }
        v[i * 4 + 3] = 1.0f;
    }
    ext_min = ext_max = hi[0] - lo[0];
    for (j = 1; j < 3; j++) {
        double e = hi[j] - lo[j];
        if (e < ext_min) ext_min = e;
        if (e > ext_max) ext_max = e;
    }
    if (ext_max > 30.0 || ext_min < s_soft_minext || !soft_cone(b, v, n, lo, hi)) {
        if (s_soft_log_frame == s_frame)
            LOGE("soft candidate tex %08X n %u: not a cone (extents %.3g..%.3g)\n",
                 b->tex_va[0], n, ext_min, ext_max);
        free(v);
        return 0;
    }

    /* Its box on screen (the whole surface if a vertex is behind the eye):
     * the blur radius follows the cone's size there. */
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            M[i * 4 + j] = c[96 + i][j];
    kx = (double)(b->aa_sx > 0 ? b->aa_sx : 1.0f) * s->pw / s->w;
    ky = (double)(b->aa_sy > 0 ? b->aa_sy : 1.0f) * s->ph / s->h;
    x0 = (int)s->pw; y0 = (int)s->ph; x1 = y1 = 0;
    for (i = 0; i < n && !full; i++) {
        double h[4], px, py;
        for (j = 0; j < 4; j++)
            h[j] = M[j * 4] * v[i * 4] + M[j * 4 + 1] * v[i * 4 + 1] + M[j * 4 + 2] * v[i * 4 + 2] + M[j * 4 + 3];
        if (h[3] < 1e-6) {
            full = 1;
            break;
        }
        px = (h[0] / h[3] * c[160][0] + c[161][0]) * kx;
        py = (h[1] / h[3] * c[160][1] + c[161][1]) * ky;
        if (px < x0) x0 = (int)floor(px);
        if (py < y0) y0 = (int)floor(py);
        if (px > x1) x1 = (int)ceil(px);
        if (py > y1) y1 = (int)ceil(py);
    }
    free(v);
    if (full || x1 - x0 > (int)(4 * s->pw) || y1 - y0 > (int)(4 * s->ph)) {
        x0 = y0 = 0;
        x1 = (int)s->pw;
        y1 = (int)s->ph;
    }
    rad = 0.05 * s_soft_k * (x1 - x0 < y1 - y0 ? x1 - x0 : y1 - y0);
    if (rad > 0.04 * s->ph) rad = 0.04 * s->ph;
    if (rad < 1.0) rad = 1.0;
    r = (int)ceil(rad) + 2;
    x0 -= r; y0 -= r; x1 += r; y1 += r;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)s->pw) x1 = (int)s->pw;
    if (y1 > (int)s->ph) y1 = (int)s->ph;
    if (x1 <= x0 || y1 <= y0)
        return 1;                           /* off screen: nothing to draw */
    if (!soft_image(s->pw, s->ph))
        return 0;

    cr.rect.offset.x = x0;
    cr.rect.offset.y = y0;
    cr.rect.extent.width = (uint32_t)(x1 - x0);
    cr.rect.extent.height = (uint32_t)(y1 - y0);
    cr.baseArrayLayer = 0;
    cr.layerCount = 1;
    memset(&cl, 0, sizeof cl);
    cl.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;

    end_rendering();
    barrier_all();
    /* 1. the title's draw, into the scratch image, depth tested as usual */
    soft_pass(s_soft_img.cview, s->pw, s->ph, d);
    vkCmdClearAttachments(s_cb, 1, &cl, 1, &cr);
    vkCmdDrawIndexed(s_cb, n, 1, 0, 0, 0);
    s_st_calls++;
    p_end_rendering(s_cb);
    barrier_all();
    /* 2. added to the surface, blurred */
    soft_pass(s->view, s->pw, s->ph, NULL);
    {
        VkViewport vpt = { 0.0f, 0.0f, (float)s->pw, (float)s->ph, 0.0f, 1.0f };
        VkDescriptorImageInfo ii;
        VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        vkCmdBindPipeline(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_soft_pipe);
        vkCmdSetViewport(s_cb, 0, 1, &vpt);
        vkCmdSetScissor(s_cb, 0, 1, &cr.rect);
        ii.sampler = s_soft_smp;
        ii.imageView = s_soft_img.cview;
        ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        wr.dstBinding = 0;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &ii;
        p_push_desc(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_soft_layout, 0, 1, &wr);
        pc[0] = (float)rad;
        pc[1] = 1.0f / (float)s->pw;
        pc[2] = 1.0f / (float)s->ph;
        pc[3] = 0.0f;
        vkCmdPushConstants(s_cb, s_soft_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
        vkCmdDraw(s_cb, 3, 1, 0, 0);
    }
    p_end_rendering(s_cb);
    s->dirty = 1;
    s->gen++;
    s_in_render = 0;
    s_rt = NULL;
    s_rt_depth = NULL;
    /* Everything the draws cache per command buffer is disturbed. */
    s_dyn_valid = 0;
    s_desc_cb_gen = 0;
    s_cb_gen++;
    s_transfer_pending = 1;                 /* next pass: full barrier */
    s_soft_runs++;
    {
        static unsigned logged;
        if (logged++ < 4 || s_soft_log_frame == s_frame)
            LOGE("soft volume: tex %08X, %u indices, extents %.3g..%.3g, screen %dx%d, blur %.3g px\n",
                 b->tex_va[0], n, ext_min, ext_max, x1 - x0, y1 - y0, rad);
    }
    return 1;
}

static void vk_draw_raw(const Nv2aRawBatch *b)
{
    VkSurf *s, *sampled[4];
    VkDepthBuf *d;
    VkProg *p;
    Nv2aPshKey pk;
    const uint32_t *r = b->regs;
    const uint32_t *idx;
    uint32_t n, i, cls;
    VkPrimitiveTopology topo;
    VkDescriptorImageInfo img[4];
    float tscale[4][2];
    PipeKey key;
    VkPipeline pipe;
    VkDescriptorBufferInfo ub[3];
    VkWriteDescriptorSet wr[7];
    uint32_t inst_room = 0;
    void *map;
    int neon, soft;
    static VkPipeline cur_pipe;
    static uint32_t cur_pipe_gen;

    if (!ready())
        return;
    s_regs = r;
    s_batch = b;
    if (s_inst_on < 0) {
        const char *e = getenv("RECOMP_VK_INSTANCE");
        s_inst_on = !(e && *e == '0') && s_ubo_range >= VK_CONST_SIZE
                 && VK_CONST_SIZE % s_ubo_align == 0;
        if (s_inst_on && e && *e == '2')
            s_inst_alt = 1;                     /* debug: every other frame */
        fprintf(stderr, "  [VK] instancing %s (uniform range %u, alignment %u)\n",
                s_inst_on ? "on" : "off", s_ubo_range, (unsigned)s_ubo_align);
    }
    s_st_draws++;
    neon = neon_is(b, r);
    soft = !neon && soft_is(b, r);
    {
        int changed = regs_changed(r);
        if (!neon && !soft && pend_append(b, changed))
            return;
    }
    pend_flush();
    if (s_neon_n && !neon &&
        (b->surface.color_va != s_neon_q[0].s->va || !r[0x30C / 4]))
        neon_flush();                       /* their scene is complete */
    {   /* RECOMP_VK_DRAW_LOG=<frame>: every draw of that frame;
         * RECOMP_VK_SKIP_DRAW=<n>[,<n2>]: drop those draws (numbered from 0
         * each frame) -- finds which draw is what. Run with
         * RECOMP_VK_INSTANCE=0 so every draw arrives here. */
        static int init, log_frame = -1, skip[2] = { -1, -1 };
        static uint32_t num, num_frame;
        /* RECOMP_VK_DEBUG_FILE=<path>: the same while the game runs, read
         * every 30 frames, acted on when its text changes: "log <any>" logs
         * the next frame, "skiptex <hex>..." drops draws sampling those
         * textures on stage 0 (up to 8), "nosoft" anywhere turns the soft
         * volumes off, empty = nothing. */
        static const char *dbg_path;
        static char dbg_last[256];
        static uint32_t skip_tex[8], n_skip_tex;
        if (!init) {
            const char *e = getenv("RECOMP_VK_DRAW_LOG");
            init = 1;
            if (e && *e) log_frame = atoi(e);
            e = getenv("RECOMP_VK_SKIP_DRAW");
            if (e && *e) sscanf(e, "%d,%d", &skip[0], &skip[1]);
            e = getenv("RECOMP_VK_DEBUG_FILE");
            if (e && *e) dbg_path = e;
        }
        if (num_frame != s_frame) {
            num_frame = s_frame;
            num = 0;
            if (dbg_path && s_frame % 30 == 0) {
                char t[256] = "";
                FILE *f = fopen(dbg_path, "r");
                if (f) {
                    size_t k = fread(t, 1, sizeof t - 1, f);
                    t[k] = 0;
                    fclose(f);
                }
                if (strcmp(t, dbg_last)) {
                    char *w;
                    strcpy(dbg_last, t);
                    n_skip_tex = 0;
                    s_soft_pause = strstr(t, "nosoft") != NULL;
                    if ((w = strstr(t, "k=")) != NULL)
                        s_soft_k = (float)atof(w + 2);
                    if ((w = strstr(t, "maxn=")) != NULL)
                        s_soft_maxn = (uint32_t)atoi(w + 5);
                    if ((w = strstr(t, "minext=")) != NULL)
                        s_soft_minext = (float)atof(w + 7);
                    if ((w = strstr(t, "mid=")) != NULL)
                        s_soft_mid = (float)atof(w + 4);
                    if (!strncmp(t, "log", 3))
                        log_frame = (int)s_frame + 1, s_soft_log_frame = s_frame + 1;
                    else if (!strncmp(t, "skiptex", 7))
                        for (w = strtok(t + 7, " ,\r\n"); w && n_skip_tex < 8; w = strtok(NULL, " ,\r\n"))
                            skip_tex[n_skip_tex++] = (uint32_t)strtoul(w, NULL, 16);
                    fprintf(stderr, "  [VK] debug file: %s", t[0] ? dbg_last : "(empty)\n");
                }
            }
        }
        for (i = 0; i < n_skip_tex; i++)
            if (b->tex_va[0] == skip_tex[i]) {
                num++;
                return;
            }
        if (log_frame >= 0 && (int)s_frame == log_frame) {
            fprintf(stderr, "[draw %u] surf %08X %ux%u zeta %08X prim %u verts %u xform %u"
                    " vp %016llX tex %08X/%08X %08X/%08X blend %u %04X %04X eq %04X"
                    " ztest %u zfunc %04X zwrite %u cmask %08X psh %08X\n",
                    num, b->surface.color_va, b->surface.width, b->surface.height, b->zeta_va,
                    b->prim, b->vertex_count, b->xform,
                    (unsigned long long)(b->xform == 2 ? prog_hash(b) : 0),
                    b->tex_va[0], r[0x1B04 / 4], b->tex_va[1], r[0x1B44 / 4],
                    r[0x304 / 4], r[0x344 / 4], r[0x348 / 4], r[0x350 / 4],
                    r[0x30C / 4], r[0x354 / 4], r[0x35C / 4], r[0x358 / 4], r[0x1E70 / 4]);
        }
        if ((int)num == skip[0] || (int)num == skip[1]) {
            num++;
            return;
        }
        num++;
    }
    if (!prim_indices(b, &idx, &n, &topo, &cls) || !n)
        return;
    VT("draw: prim %u idx %u verts %u attrs %04X direct %04X xform %u surf %08X zeta %08X\n", b->prim, n,
       b->vertex_count, b->attr_present, b->attr_direct, b->xform, b->surface.color_va, b->zeta_va);
    s = target(&b->surface, b->zeta_va, &d);
    if (!s)
        return;
    s_drew_any = 1;
    psh_key(r, &pk);
    {
        uint32_t made = s_prog_made;
        uint64_t t0 = hz_now();
        p = prog_get(b, &pk);
        if (s_prog_made != made) {
            s_hz_progs += s_prog_made - made;
            s_hz_prog_ns += hz_now() - t0;
        }
    }
    if (!p)
        return;
    s_hz_draws++;

    /* Textures first: uploads end the rendering pass. */
    for (i = 0; i < 4; i++)
        bind_stage(r, (int)i, tscale[i], &img[i], &sampled[i]);
    for (i = 0; i < 4; i++)
        if (sampled[i] == s) {
            s_st_self++;
            break;
        }
    for (i = 0; i < 4; i++)
        if (sampled[i] && sampled[i]->dirty && sampled[i] != s) {
            end_rendering();                 /* next begin_rendering barriers */
            s_read_pending = 1;
            break;
        }

    memset(&key, 0, sizeof key);
    key.prog = (int)(p - s_prog);
    if (r[0x304 / 4]) {
        key.blend = 1; key.bsrc = r[0x344 / 4]; key.bdst = r[0x348 / 4]; key.beq = r[0x350 / 4];
    }
    {
        uint32_t cm = r[0x358 / 4], m = 0;
        if (cm & 0x00010000u) m |= VK_COLOR_COMPONENT_R_BIT;
        if (cm & 0x00000100u) m |= VK_COLOR_COMPONENT_G_BIT;
        if (cm & 0x00000001u) m |= VK_COLOR_COMPONENT_B_BIT;
        if (cm & 0x01000000u) m |= VK_COLOR_COMPONENT_A_BIT;
        key.cmask = m;
    }
    key.depth = d != NULL;
    key.topo = cls;
    /* ALPHA_TEST_ENABLE off or ALPHA_FUNC ALWAYS (RECOMP_VK_NAT=0: never). */
    {
        static int nat_env = -1;
        if (nat_env < 0) {
            const char *e = getenv("RECOMP_VK_NAT");
            nat_env = !(e && *e == '0');
        }
        key.nat = nat_env && (!r[0x300 / 4] || r[0x33C / 4] == 0x207);
    }
    pipe = pipe_get(&key);
    if (!pipe)
        return;

    {
        /* Everything this draw puts in the ring, reserved now: a flush
         * later in the draw would reuse the ring under its own uniforms. */
        VkDeviceSize need = 2 * 4096 + sizeof(VsBlock) + sizeof(FsBlock) + VK_CONST_SIZE + (VkDeviceSize)n * 4
                          + NV2A_RAW_ATTRS * 16 + 16 * 16;
        uint32_t a;
        for (a = 0; a < NV2A_RAW_ATTRS; a++)
            if (b->attr_present & (1u << a)) {
                uint32_t st = (b->attr_direct & (1u << a)) ? b->direct[a].stride : 0;
                need += (VkDeviceSize)b->vertex_count * (st > 16 ? st : 16) + 16;
            }
        if (s_f->ring_off + need > RING_BYTES) {
            void *tmp;
            if (need > RING_BYTES) return;
            ring_alloc(RING_BYTES, 16, &tmp);       /* forces the flush */
            s_f->ring_off = 0;
        }
    }
    begin_rendering(s, d);
    s->dirty = 1;
    s->gen++;
    for (i = 0; i < 4; i++)
        if (sampled[i] && sampled[i] != s)
            sampled[i]->sampled = 1;
    if (pipe != cur_pipe || cur_pipe_gen != s_cb_gen) {
        vkCmdBindPipeline(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        cur_pipe = pipe;
        cur_pipe_gen = s_cb_gen;
    }
    apply_dynamic(r, d != NULL, topo);
    set_surface_scissor(r, s);

    /* Uniforms. */
    {
        VsBlock vblock, *vb = &vblock;
        FsBlock fblock, *fb = &fblock;
        VkDeviceSize vat;
        memset(vb, 0, sizeof *vb);
        vb->surf[0] = 2.0f / (float)s->w;
        vb->surf[1] = 2.0f / (float)s->h;
        vb->surf[2] = 1.0f / (float)zmax_of(r);
        vb->surf[3] = 0.5f - 0.5f * (float)s->w / (float)s->pw; /* see nv2a_snap */
        vb->snap_y = 0.5f - 0.5f * (float)s->h / (float)s->ph;
        memcpy(vb->m, b->composite, sizeof vb->m);
        memcpy(vb->vpoff, b->vp_offset, sizeof vb->vpoff);
        vb->aa[0] = b->aa_sx > 0 ? b->aa_sx : 1.0f;
        vb->aa[1] = b->aa_sy > 0 ? b->aa_sy : 1.0f;
        vb->xform = b->xform == 1 ? 1 : 0;
        if (!uniform_upload(vb, sizeof *vb, &vat)) return;
        ub[0].buffer = s_f->ring;
        ub[0].offset = vat;
        ub[0].range = sizeof(VsBlock);

        {
            VkDeviceSize fat;
            memset(fb, 0, sizeof *fb);
            for (i = 0; i < 4; i++) {
                fb->tscale[i][0] = tscale[i][0];
                fb->tscale[i][1] = tscale[i][1];
            }
            for (i = 0; i < 8; i++) {
                argb_vec4(r[0xA60 / 4 + i], fb->c0[i]);
                argb_vec4(r[0xA80 / 4 + i], fb->c1[i]);
            }
            argb_vec4(r[0x1E20 / 4], fb->fc0);
            argb_vec4(r[0x1E24 / 4], fb->fc1);
            {
                uint32_t fc = r[0x2A8 / 4];
                fb->fog[0] = byte_f(fc, 0); fb->fog[1] = byte_f(fc, 8);
                fb->fog[2] = byte_f(fc, 16); fb->fog[3] = byte_f(fc, 24);
            }
            fb->afunc = r[0x300 / 4] ? (int32_t)r[0x33C / 4] : 0x207;
            fb->aref = (float)(r[0x340 / 4] & 0xFF);
            if (!uniform_upload(fb, sizeof *fb, &fat)) return;
            ub[1].buffer = s_f->ring;
            ub[1].offset = fat;
            ub[1].range = sizeof(FsBlock);
        }
    }
    if (!upload_vertices(b))
        return;
    {
        VkDeviceSize iat;
        if (b->vertex_count <= 65536) {
            uint16_t *o;
            iat = ring_alloc((VkDeviceSize)n * 2, 4, &map);
            o = (uint16_t *)map;
            if (!o) return;
            for (i = 0; i < n; i++)
                o[i] = (uint16_t)idx[i];
            vkCmdBindIndexBuffer(s_cb, s_f->ring, iat, VK_INDEX_TYPE_UINT16);
        } else {
            iat = ring_alloc((VkDeviceSize)n * 4, 4, &map);
            if (!map) return;
            memcpy(map, idx, (size_t)n * 4);
            vkCmdBindIndexBuffer(s_cb, s_f->ring, iat, VK_INDEX_TYPE_UINT32);
        }
    }
    {
        /* Constants last: repeats append theirs right behind (pend_append). */
        VkDeviceSize cat, range;
        /* The same constants as the last upload in this command buffer:
         * its offset again (a run held for instancing then cannot append
         * behind it -- pend_append checks -- and draws one by one). */
        if (cache_on() && s_const_gen && s_const_gen == b->vp_const_gen && s_const_cb_gen == s_cb_gen
            && !memcmp(s_const_last, b->vp_consts, VK_CONST_SIZE)) {
            cat = s_const_at;
            s_st_chit++;
        } else {
            cat = ring_alloc(VK_CONST_SIZE, s_ubo_align, &map);
            if (!map) return;
            memcpy(map, b->vp_consts, VK_CONST_SIZE);
            if (cache_on()) {
                memcpy(s_const_last, b->vp_consts, VK_CONST_SIZE);
                s_const_gen = b->vp_const_gen;
                s_const_cb_gen = s_cb_gen;
                s_const_at = cat;
            }
        }
        range = (VkDeviceSize)VK_CONST_SIZE * VK_INST_MAX;
        if (range > s_ubo_range) range = s_ubo_range;
        if (cat + range > RING_BYTES) range = RING_BYTES - cat;
        range = range / VK_CONST_SIZE * VK_CONST_SIZE;
        inst_room = (uint32_t)(range / VK_CONST_SIZE);
        ub[2].buffer = s_f->ring;
        ub[2].offset = cat;
        ub[2].range = range;
    }
    memset(wr, 0, sizeof wr);
    for (i = 0; i < 7; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstBinding = i;
        wr[i].descriptorCount = 1;
        if (i < 2 || i == 6) {
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            wr[i].pBufferInfo = &ub[i == 6 ? 2 : i];
        } else {
            wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[i].pImageInfo = &img[i - 2];
        }
    }
    push_draw_descriptors(wr);

    VT("  vkCmdDrawIndexed %u\n", n);
    /* The constants were the ring's last allocation, so a repeat's set
     * lands right behind them (pend_append). */
    /* A neon floor glow becomes a queued light (neon_flush), which also
     * draws the glow itself with soft ends; the title's decal is drawn
     * only if that fails. */
    if (neon && neon_light(b, s, d, &img[0])) {
        /* nothing more */
    } else if (soft && soft_draw(b, s, d, idx, n)) {
        /* nothing more */
    } else if (!neon && !soft && pend_eligible(b) && inst_room > 1) {
        pend_hold(b, n, ub[2].offset, inst_room);
    } else {
        vkCmdDrawIndexed(s_cb, n, 1, 0, 0, 0);
        s_st_calls++;
    }
    if (s_vtrace > 0)
        s_vtrace--;
}

static void vk_clear(const Nv2aSurface *sf, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    VkSurf *s;
    VkDepthBuf *d;
    VkClearAttachment ca[2];
    VkClearRect rect;
    uint32_t nca = 0;

    if (!ready())
        return;
    pend_flush();
    neon_flush();
    s = target(sf, rs ? rs->zeta_va : 0, &d);
    if (!s)
        return;
    memset(&rect, 0, sizeof rect);
    rect.layerCount = 1;
    rect.rect.extent.width = s->pw;
    rect.rect.extent.height = s->ph;
    if (s_regs) {
        uint32_t hz = s_regs[0x1D98 / 4], vt = s_regs[0x1D9C / 4];
        uint32_t x0 = (hz & 0xFFFF) * s->aa_sx, x1 = ((hz >> 16) + 1) * s->aa_sx;
        uint32_t y0 = (vt & 0xFFFF) * s->aa_sy, y1 = ((vt >> 16) + 1) * s->aa_sy;
        if (x1 > s->w) x1 = s->w;
        if (y1 > s->h) y1 = s->h;
        if (x1 > x0 && y1 > y0) {
            uint32_t px0 = to_stored(x0, s->pw, s->w), py0 = to_stored(y0, s->ph, s->h);
            rect.rect.offset.x = (int32_t)px0;
            rect.rect.offset.y = (int32_t)py0;
            rect.rect.extent.width = to_stored(x1, s->pw, s->w) - px0;
            rect.rect.extent.height = to_stored(y1, s->ph, s->h) - py0;
        }
    }
    if (d && rect.rect.extent.width > d->pw - (uint32_t)rect.rect.offset.x)
        rect.rect.extent.width = d->pw - (uint32_t)rect.rect.offset.x;
    if (d && rect.rect.extent.height > d->ph - (uint32_t)rect.rect.offset.y)
        rect.rect.extent.height = d->ph - (uint32_t)rect.rect.offset.y;
    memset(ca, 0, sizeof ca);
    if ((flags & 0xF0) == 0xF0) {
        ca[nca].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca[nca].colorAttachment = 0;
        argb_vec4(argb, ca[nca].clearValue.color.float32);
        nca++;
    } else if (flags & 0xF0) {
        static int warned;
        if (!warned++)
            LOGE("clear with a partial colour mask (0x%X) not done yet\n", flags & 0xF0);
    }
    if (d && (flags & 0x3)) {
        uint32_t zmax = s_regs ? zmax_of(s_regs) : 0xFFFFFFu;
        uint32_t z = zmax == 0xFFFFu ? (zstencil & 0xFFFF) : (zstencil >> 8);
        ca[nca].aspectMask = ((flags & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                             ((flags & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        ca[nca].clearValue.depthStencil.depth = (float)((double)z / (double)zmax);
        ca[nca].clearValue.depthStencil.stencil = zstencil & 0xFF;
        nca++;
    }
    if (!nca)
        return;
    VT("clear %08X %ux%u flags %X rect %d,%d %ux%u depth %p\n", s->va, s->pw, s->ph, flags,
       rect.rect.offset.x, rect.rect.offset.y, rect.rect.extent.width, rect.rect.extent.height, (void *)d);
    begin_rendering(s, d);
    vkCmdClearAttachments(s_cb, nca, ca, 1, &rect);
    VT("  cleared\n");
    s->dirty = 1;
    s->gen++;
}

static void dump_bmp(const char *path, const uint8_t *bgra, uint32_t w, uint32_t h)
{
    FILE *f = fopen(path, "wb");
    uint8_t hdr[54] = { 'B', 'M' };
    uint32_t row = w * 3, pad = (4 - (row & 3)) & 3, size = 54 + (row + pad) * h, y, x;
    if (!f)
        return;
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    for (y = h; y-- > 0; ) {
        const uint8_t *p = bgra + (size_t)y * w * 4;
        for (x = 0; x < w; x++)
            fwrite(p + x * 4, 1, 3, f);
        fwrite("\0\0\0", 1, pad, f);
    }
    fclose(f);
}

/* RECOMP_GL_DUMP: read the surface back (waits for the GPU). */
static void dump_surface(VkSurf *s, const char *path)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkBuffer buf;
    VkDeviceMemory mem;
    VkMemoryRequirements rq;
    VkBufferImageCopy rg;
    void *ptr;

    bci.size = (VkDeviceSize)s->pw * s->ph * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(s_dev, &bci, NULL, &buf) != VK_SUCCESS)
        return;
    vkGetBufferMemoryRequirements(s_dev, buf, &rq);
    mem = alloc_mem(rq, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!mem) { vkDestroyBuffer(s_dev, buf, NULL); return; }
    vkBindBufferMemory(s_dev, buf, mem, 0);
    end_rendering();
    barrier_all();
    memset(&rg, 0, sizeof rg);
    rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    rg.imageSubresource.layerCount = 1;
    rg.imageExtent.width = s->pw;
    rg.imageExtent.height = s->ph;
    rg.imageExtent.depth = 1;
    {
        /* A 16-bit surface goes through an 8-bit copy first. */
        VkImage src = s->image, t8 = VK_NULL_HANDLE;
        VkImageView t8v = VK_NULL_HANDLE;
        VkDeviceMemory t8m = VK_NULL_HANDLE;
        if (s->fmt && s->fmt != VK_FORMAT_B8G8R8A8_UNORM &&
            make_image(s->pw, s->ph, VK_FORMAT_B8G8R8A8_UNORM,
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT, &t8, &t8v, &t8m)) {
            VkImageBlit bl;
            memset(&bl, 0, sizeof bl);
            bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bl.srcSubresource.layerCount = 1;
            bl.srcOffsets[1].x = (int32_t)s->pw;
            bl.srcOffsets[1].y = (int32_t)s->ph;
            bl.srcOffsets[1].z = 1;
            bl.dstSubresource = bl.srcSubresource;
            bl.dstOffsets[1] = bl.srcOffsets[1];
            barrier_all();
            vkCmdBlitImage(s_cb, s->image, VK_IMAGE_LAYOUT_GENERAL, t8, VK_IMAGE_LAYOUT_GENERAL,
                           1, &bl, VK_FILTER_NEAREST);
            barrier_all();
            src = t8;
        }
        vkCmdCopyImageToBuffer(s_cb, src, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &rg);
        flush_frame_wait();
        if (t8) {
            vkDestroyImageView(s_dev, t8v, NULL);
            vkDestroyImage(s_dev, t8, NULL);
            vkFreeMemory(s_dev, t8m, NULL);
        }
    }
    if (vkMapMemory(s_dev, mem, 0, bci.size, 0, &ptr) == VK_SUCCESS) {
        dump_bmp(path, (const uint8_t *)ptr, s->pw, s->ph);
        vkUnmapMemory(s_dev, mem);
    }
    vkDestroyBuffer(s_dev, buf, NULL);
    vkFreeMemory(s_dev, mem, NULL);
}

/* ── Present pass (FXAA, FSR 1) ───────────────────────────────────────
 * RECOMP_VK_FXAA=0: the presented surface is blitted to the swapchain as
 * before. Otherwise one full-screen draw scales it with FXAA 3.11 (quality
 * preset, 8 search steps) worked out in the surface's texels: a fixed GPU
 * cost per frame, no draws or CPU work added.
 *
 * When the picture is shown larger than it is stored (a scale below the
 * screen's, e.g. 1.5x = 720 rows on the Steam Deck's 800) AMD FidelityFX
 * Super Resolution 1 enlarges it instead of the bilinear filter: FXAA at
 * the surface's size (if on) -> EASU, the edge-adaptive upscale, into a
 * screen-sized image -> RCAS, the contrast-adaptive sharpen, onto the
 * swapchain. EASU/RCAS below follow ffx_fsr1.h (FP32 path, MIT licence,
 * (c) 2021 Advanced Micro Devices), with plain texel fetches instead of
 * gathers. Options -> Video -> Upscaling (nv2a_vk_fsr); RECOMP_VK_FSR=0
 * off; RECOMP_VK_FSR_SHARP = RCAS sharpness in stops (0 = most, default
 * 0.25). A picture shown at or below its stored size never uses it. */
enum { PP_FXAA, PP_EASU, PP_RCAS, PP_KINDS };
static int s_fxaa = -1, s_fsr = -1;
static float s_fsr_sharp = 0.25f;
static VkDescriptorSetLayout s_pp_dsl;
static VkPipelineLayout      s_pp_layout;
static VkSampler             s_pp_sampler;
static struct { VkFormat fmt; VkPipeline pipe; } s_pp[PP_KINDS][2];
#define PP_FMT s_surf_fmt                          /* the FSR chain's own images */

/* Ordered dither into an 8-bit target (16-bit surfaces): pc.x.y = 1/255. */
#define PP_DITHER \
    "float pp_dither() { return fract(52.9829189 * fract(dot(gl_FragCoord.xy, " \
    "vec2(0.06711056, 0.00583715)))) - 0.5; }\n"

static const char s_pp_vs[] =
    "#version 450\n"
    "void main() {\n"
    "    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char s_pp_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { vec4 rect; vec4 rcp; vec4 x; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    PP_DITHER
    "float L(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "float Lat(vec2 uv) { return L(textureLod(src, uv, 0.0).rgb); }\n"
    "#define LO(x, y) L(textureLodOffset(src, uv, 0.0, ivec2(x, y)).rgb)\n"
    "const float Q[8] = float[](1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 4.0, 8.0);\n"
    "void main() {\n"
    "    vec2 uv = (gl_FragCoord.xy - pc.rect.xy) / pc.rect.zw;\n"
    "    vec2 r = pc.rcp.xy;\n"
    "    vec4 cM = textureLod(src, uv, 0.0);\n"
    "    float lM = L(cM.rgb), lD = LO(0, 1), lU = LO(0, -1), lL = LO(-1, 0), lR = LO(1, 0);\n"
    "    float mx = max(lM, max(max(lD, lU), max(lL, lR)));\n"
    "    float mn = min(lM, min(min(lD, lU), min(lL, lR)));\n"
    "    float range = mx - mn;\n"
    "    if (range < max(0.0312, mx * 0.125)) { o = vec4(cM.rgb + pp_dither() * pc.x.y, 1.0); return; }\n"
    "    float lDL = LO(-1, 1), lUR = LO(1, -1), lUL = LO(-1, -1), lDR = LO(1, 1);\n"
    "    float lDU = lD + lU, lLR = lL + lR;\n"
    "    float lLc = lDL + lUL, lDc = lDL + lDR, lRc = lDR + lUR, lUc = lUR + lUL;\n"
    "    float eH = abs(-2.0 * lL + lLc) + abs(-2.0 * lM + lDU) * 2.0 + abs(-2.0 * lR + lRc);\n"
    "    float eV = abs(-2.0 * lU + lUc) + abs(-2.0 * lM + lLR) * 2.0 + abs(-2.0 * lD + lDc);\n"
    "    bool hor = eH >= eV;\n"
    "    float l1 = hor ? lU : lL, l2 = hor ? lD : lR;\n"
    "    float g1 = l1 - lM, g2 = l2 - lM;\n"
    "    bool steep1 = abs(g1) >= abs(g2);\n"
    "    float gs = 0.25 * max(abs(g1), abs(g2));\n"
    "    float step = hor ? r.y : r.x, avg;\n"
    "    if (steep1) { step = -step; avg = 0.5 * (l1 + lM); } else avg = 0.5 * (l2 + lM);\n"
    "    vec2 cur = uv;\n"
    "    if (hor) cur.y += step * 0.5; else cur.x += step * 0.5;\n"
    "    vec2 off = hor ? vec2(r.x, 0.0) : vec2(0.0, r.y);\n"
    "    vec2 uv1 = cur - off, uv2 = cur + off;\n"
    "    float e1 = Lat(uv1) - avg, e2 = Lat(uv2) - avg;\n"
    "    bool r1 = abs(e1) >= gs, r2 = abs(e2) >= gs;\n"
    "    if (!r1) uv1 -= off;\n"
    "    if (!r2) uv2 += off;\n"
    "    for (int i = 2; i < 8 && !(r1 && r2); i++) {\n"
    "        if (!r1) e1 = Lat(uv1) - avg;\n"
    "        if (!r2) e2 = Lat(uv2) - avg;\n"
    "        r1 = abs(e1) >= gs; r2 = abs(e2) >= gs;\n"
    "        if (!r1) uv1 -= off * Q[i];\n"
    "        if (!r2) uv2 += off * Q[i];\n"
    "    }\n"
    "    float d1 = hor ? uv.x - uv1.x : uv.y - uv1.y;\n"
    "    float d2 = hor ? uv2.x - uv.x : uv2.y - uv.y;\n"
    "    bool dir1 = d1 < d2;\n"
    "    float px = -min(d1, d2) / (d1 + d2) + 0.5;\n"
    "    bool ok = ((dir1 ? e1 : e2) < 0.0) != (lM < avg);\n"
    "    float fin = ok ? px : 0.0;\n"
    "    float la = (1.0 / 12.0) * (2.0 * (lDU + lLR) + lLc + lRc);\n"
    "    float s1 = clamp(abs(la - lM) / range, 0.0, 1.0);\n"
    "    float s2 = (-2.0 * s1 + 3.0) * s1 * s1;\n"
    "    fin = max(fin, s2 * s2 * 0.75);\n"
    "    if (hor) uv.y += fin * step; else uv.x += fin * step;\n"
    "    o = vec4(textureLod(src, uv, 0.0).rgb + pp_dither() * pc.x.y, 1.0);\n"
    "}\n";

/* FSR 1 EASU: rect = the picture on the target (x, y, w, h), rcp.zw = the
 * source's size. 12 taps around the source texel f:
 *     b c
 *   e f g h
 *   i j k l
 *     n o                                                                */
static const char s_easu_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { vec4 rect; vec4 rcp; vec4 x; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 T(ivec2 p) { return texelFetch(src, clamp(p, ivec2(0), ivec2(pc.rcp.zw) - 1), 0).rgb; }\n"
    "float Lm(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }\n"
    "void setF(inout vec2 dir, inout float len, float w,\n"
    "          float lA, float lB, float lC, float lD, float lE) {\n"
    "    float lenX = max(abs(lD - lC), abs(lC - lB));\n"
    "    lenX = lenX > 0.0 ? 1.0 / lenX : 0.0;\n"
    "    float dirX = lD - lB;\n"
    "    dir.x += dirX * w;\n"
    "    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);\n"
    "    len += lenX * lenX * w;\n"
    "    float lenY = max(abs(lE - lC), abs(lC - lA));\n"
    "    lenY = lenY > 0.0 ? 1.0 / lenY : 0.0;\n"
    "    float dirY = lE - lA;\n"
    "    dir.y += dirY * w;\n"
    "    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);\n"
    "    len += lenY * lenY * w;\n"
    "}\n"
    "void tap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len2,\n"
    "         float lob, float clp, vec3 c) {\n"
    "    vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len2;\n"
    "    float d2 = min(dot(v, v), clp);\n"
    "    float wB = 0.4 * d2 - 1.0, wA = lob * d2 - 1.0;\n"
    "    wB *= wB; wA *= wA;\n"
    "    wB = 1.5625 * wB - 0.5625;\n"
    "    float w = wB * wA;\n"
    "    aC += c * w; aW += w;\n"
    "}\n"
    "void main() {\n"
    "    vec2 pp = (gl_FragCoord.xy - pc.rect.xy) * (pc.rcp.zw / pc.rect.zw) - 0.5;\n"
    "    vec2 fp = floor(pp);\n"
    "    pp -= fp;\n"
    "    ivec2 F = ivec2(fp);\n"
    "    vec3 b = T(F + ivec2(0, -1)), c = T(F + ivec2(1, -1));\n"
    "    vec3 e = T(F + ivec2(-1, 0)), f = T(F), g = T(F + ivec2(1, 0)), h = T(F + ivec2(2, 0));\n"
    "    vec3 i = T(F + ivec2(-1, 1)), j = T(F + ivec2(0, 1)), k = T(F + ivec2(1, 1)), l = T(F + ivec2(2, 1));\n"
    "    vec3 n = T(F + ivec2(0, 2)), q = T(F + ivec2(1, 2));\n"
    "    float bL = Lm(b), cL = Lm(c), eL = Lm(e), fL = Lm(f), gL = Lm(g), hL = Lm(h);\n"
    "    float iL = Lm(i), jL = Lm(j), kL = Lm(k), lL = Lm(l), nL = Lm(n), qL = Lm(q);\n"
    "    vec2 dir = vec2(0.0);\n"
    "    float len = 0.0;\n"
    "    setF(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
    "    setF(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
    "    setF(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
    "    setF(dir, len, pp.x * pp.y, gL, jL, kL, lL, qL);\n"
    "    float dirR = dot(dir, dir);\n"
    "    bool zro = dirR < 1.0 / 32768.0;\n"
    "    dirR = zro ? 1.0 : inversesqrt(dirR);\n"
    "    if (zro) dir.x = 1.0;\n"
    "    dir *= dirR;\n"
    "    len *= 0.5;\n"
    "    len *= len;\n"
    "    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
    "    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
    "    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;\n"
    "    float clp = 1.0 / lob;\n"
    "    vec3 mn4 = min(min(f, g), min(j, k)), mx4 = max(max(f, g), max(j, k));\n"
    "    vec3 aC = vec3(0.0);\n"
    "    float aW = 0.0;\n"
    "    tap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, b);\n"
    "    tap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, c);\n"
    "    tap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, i);\n"
    "    tap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, j);\n"
    "    tap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, f);\n"
    "    tap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, e);\n"
    "    tap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, k);\n"
    "    tap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, l);\n"
    "    tap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, h);\n"
    "    tap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, g);\n"
    "    tap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, q);\n"
    "    tap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, n);\n"
    "    o = vec4(min(mx4, max(mn4, aC / aW)), 1.0);\n"
    "}\n";

/* FSR 1 RCAS with its noise limiter: the source is the EASU image, the
 * same size as the target, read at the same pixel; x.x = sharpness
 * (exp2(-stops)). */
static const char s_rcas_fs[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform P { vec4 rect; vec4 rcp; vec4 x; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "vec3 T(ivec2 p) { return texelFetch(src, clamp(p, ivec2(0), ivec2(pc.rcp.zw) - 1), 0).rgb; }\n"
    "float Lm(vec3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }\n"
    PP_DITHER
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    vec3 b = T(p + ivec2(0, -1)), d = T(p + ivec2(-1, 0)), e = T(p);\n"
    "    vec3 f = T(p + ivec2(1, 0)), h = T(p + ivec2(0, 1));\n"
    "    float bL = Lm(b), dL = Lm(d), eL = Lm(e), fL = Lm(f), hL = Lm(h);\n"
    "    float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"
    "    float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
    "    nz = clamp(abs(nz) / max(rng, 1.0 / 65536.0), 0.0, 1.0);\n"
    "    nz = -0.5 * nz + 1.0;\n"
    "    vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
    "    vec3 hitMin = mn4 / max(4.0 * mx4, vec3(1.0 / 65536.0));\n"
    "    vec3 hitMax = (1.0 - mx4) / min(4.0 * mn4 - 4.0, vec3(-1.0 / 65536.0));\n"
    "    vec3 lobe3 = max(-hitMin, hitMax);\n"
    "    float lobe = max(-0.1875, min(max(lobe3.r, max(lobe3.g, lobe3.b)), 0.0)) * pc.x.x;\n"
    "    lobe *= nz;\n"
    "    o = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0) + pp_dither() * pc.x.y, 1.0);\n"
    "}\n";

static int fxaa_on(void)
{
    if (s_fxaa < 0) {
        const char *e = getenv("RECOMP_VK_FXAA");
        s_fxaa = !(e && *e == '0');
    }
    return s_fxaa && nv2a_vk_fxaa;
}

static int fsr_on(void)
{
    if (s_fsr < 0) {
        const char *e = getenv("RECOMP_VK_FSR");
        s_fsr = !(e && *e == '0');
        e = getenv("RECOMP_VK_FSR_SHARP");
        if (e && *e)
            s_fsr_sharp = (float)strtod(e, NULL);
        if (s_fsr_sharp < 0.0f)
            s_fsr_sharp = 0.0f;
    }
    return s_fsr && nv2a_vk_fsr;
}

/* RECOMP_PRESENT_FILL=1: fill the screen's height, cutting the sides (vk_flip). */
static int present_fill(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_PRESENT_FILL");
        on = e && *e == '1';
    }
    return on;
}

/* Where surface s goes on a ww x wh screen: the logical aspect (16:9 for
 * a widescreen title), letterboxed. Rows are top-first on both sides. */
static void present_rect(VkSurf *s, float ww, float wh, int *dx, int *dy, int *dw, int *dh)
{
    float lw = (float)s->w / (float)s->aa_sx, lh = (float)s->h / (float)s->aa_sy, scale;
    if (xbox_video_widescreen() && lw < lh * 1.5f)
        lw = lh * nv2a_vk_wide_aspect;
    scale = ww / lw < wh / lh ? ww / lw : wh / lh;
    /* RECOMP_PRESENT_FILL=1 (Steam Deck default): a screen narrower than
     * the picture (16:9 on 16:10) is filled to its height and the sides
     * are cut instead of bars above and below. Never past 4:3, where the
     * title keeps its HUD. */
    if (present_fill() && ww / lw < wh / lh) {
        float fill = wh / lh;
        if (lw * fill > ww * (lw / lh) / (4.0f / 3.0f))
            fill = ww * (lw / lh) / (4.0f / 3.0f) / lw;
        scale = fill;
    }
    *dw = (int)(lw * scale); *dh = (int)(lh * scale);
    *dx = ((int)ww - *dw) / 2; *dy = ((int)wh - *dh) / 2;
}

static VkPipeline pp_pipe(int kind, VkFormat fmt)
{
    static const char *const fs_src[PP_KINDS] = { s_pp_fs, s_easu_fs, s_rcas_fs };
    static const char *const name[PP_KINDS] = { "FXAA", "FSR EASU", "FSR RCAS" };
    VkGraphicsPipelineCreateInfo ci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo rci = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkShaderModule vs, fs;
    VkPipeline pipe = VK_NULL_HANDLE;
    int i;

    for (i = 0; i < 2; i++)
        if (s_pp[kind][i].pipe && s_pp[kind][i].fmt == fmt)
            return s_pp[kind][i].pipe;
    if (!s_pp_layout) {
        VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                           VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
        VkDescriptorSetLayoutCreateInfo lci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48 };
        VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        lci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        lci.bindingCount = 1;
        lci.pBindings = &b;
        if (vkCreateDescriptorSetLayout(s_dev, &lci, NULL, &s_pp_dsl) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s_pp_dsl;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &pr;
        if (vkCreatePipelineLayout(s_dev, &pli, NULL, &s_pp_layout) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
        sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(s_dev, &sci, NULL, &s_pp_sampler) != VK_SUCCESS)
            return VK_NULL_HANDLE;
    }
    vs = compile(GLSLANG_STAGE_VERTEX, s_pp_vs);
    fs = compile(GLSLANG_STAGE_FRAGMENT, fs_src[kind]);
    if (vs && fs) {
        memset(st, 0, sizeof st);
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs;
        st[1].pName = "main";
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        vp.viewportCount = vp.scissorCount = 1;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        memset(&ba, 0, sizeof ba);
        ba.colorWriteMask = 0xF;
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        dy.dynamicStateCount = 2;
        dy.pDynamicStates = dyn;
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &fmt;
        ci.pNext = &rci;
        ci.stageCount = 2;
        ci.pStages = st;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dy;
        ci.layout = s_pp_layout;
        if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &ci, NULL, &pipe) != VK_SUCCESS)
            pipe = VK_NULL_HANDLE;
    }
    if (vs) vkDestroyShaderModule(s_dev, vs, NULL);
    if (fs) vkDestroyShaderModule(s_dev, fs, NULL);
    if (!pipe) {
        LOGE("%s pipeline failed; presenting without it\n", name[kind]);
        if (kind == PP_FXAA)
            s_fxaa = 0;
        else
            s_fsr = 0;
        return VK_NULL_HANDLE;
    }
    i = s_pp[kind][0].pipe ? 1 : 0;
    if (s_pp[kind][i].pipe)                     /* a third format: never in practice */
        vkDestroyPipeline(s_dev, s_pp[kind][i].pipe, NULL);
    s_pp[kind][i].fmt = fmt;
    s_pp[kind][i].pipe = pipe;
    return pipe;
}

/* One present-chain draw: source view (sw x sh, GENERAL) through `kind`
 * into the rectangle (dx, dy, dw, dh) of dst (cleared to black around
 * it), left in layout `final`. Recorded outside rendering; 0 = not
 * recorded. */
static int pp_pass(int kind, VkImageView src, uint32_t sw, uint32_t sh,
                   VkImage dst, VkImageView dview, VkFormat fmt, VkExtent2D ext,
                   int dx, int dy, int dw, int dh, VkImageLayout final,
                   VkPipelineStageFlags final_stage)
{
    VkPipeline pipe = pp_pipe(kind, fmt);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkViewport vp = { (float)dx, (float)dy, (float)dw, (float)dh, 0.0f, 1.0f };
    VkRect2D sc = { { dx, dy }, { (uint32_t)dw, (uint32_t)dh } };
    /* A picture wider than the target (RECOMP_PRESENT_FILL) keeps its
     * viewport off the edges; the scissor must stay inside. */
    if (sc.offset.x < 0) {
        sc.offset.x = 0;
        sc.extent.width = ext.width;
    }
    if (sc.offset.y < 0) {
        sc.offset.y = 0;
        sc.extent.height = ext.height;
    }
    VkDescriptorImageInfo ii;
    VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    float pc[12];

    if (!pipe || !dview)
        return 0;
    end_rendering();
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = dst;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    /* The FSR chain's images are read by the previous frame's next pass:
     * wait for its fragment shaders before overwriting them. */
    vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    ca.imageView = dview;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color.float32[3] = 1.0f;
    ri.renderArea.extent = ext;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    p_begin_rendering(s_cb, &ri);
    vkCmdBindPipeline(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdSetViewport(s_cb, 0, 1, &vp);
    vkCmdSetScissor(s_cb, 0, 1, &sc);
    ii.sampler = s_pp_sampler;
    ii.imageView = src;
    ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    wr.dstBinding = 0;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    p_push_desc(s_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_pp_layout, 0, 1, &wr);
    s_desc_cb_gen = 0;                  /* s_layout's pushed set is disturbed */
    pc[0] = (float)dx; pc[1] = (float)dy; pc[2] = (float)dw; pc[3] = (float)dh;
    pc[4] = 1.0f / (float)sw; pc[5] = 1.0f / (float)sh;
    pc[6] = (float)sw; pc[7] = (float)sh;
    pc[8] = exp2f(-s_fsr_sharp);
    /* 16-bit picture into an 8-bit target: dither the step away */
    pc[9] = (s_surf_fmt != VK_FORMAT_B8G8R8A8_UNORM && fmt != s_surf_fmt) ? 1.0f / 255.0f : 0.0f;
    pc[10] = pc[11] = 0.0f;
    vkCmdPushConstants(s_cb, s_pp_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vkCmdDraw(s_cb, 3, 1, 0, 0);
    p_end_rendering(s_cb);
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = final == VK_IMAGE_LAYOUT_GENERAL ? VK_ACCESS_MEMORY_READ_BIT : 0;
    b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.newLayout = final;
    vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, final_stage,
                         0, 0, NULL, 0, NULL, 1, &b);
    s_dyn_valid = 0;
    return 1;
}

/* A w x h image of the present chain (PP_FMT), made or remade on a size
 * change; 0 = none. */
static int pp_target(VkSurf *t, uint32_t w, uint32_t h, VkImageUsageFlags extra)
{
    if (t->image && (t->pw != w || t->ph != h)) {
        garbage_add(t->image, t->view, t->mem);
        memset(t, 0, sizeof *t);
    }
    if (!t->image) {
        if (!make_image(w, h, PP_FMT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_SAMPLED_BIT | extra,
                        VK_IMAGE_ASPECT_COLOR_BIT, &t->image, &t->view, &t->mem)) {
            memset(t, 0, sizeof *t);
            return 0;
        }
        t->pw = t->w = w;
        t->ph = t->h = h;
        t->fmt = PP_FMT;
    }
    return 1;
}

/* Surface s into the rectangle (dx, dy, dw, dh) of dst (ext big), cleared
 * to black around it, left in layout `final`: FXAA and/or FSR 1, as the
 * options say. 0 = nothing recorded (the caller blits). */
static int present_picture(VkSurf *s, VkImage dst, VkImageView dview, VkFormat fmt,
                           VkExtent2D ext, int dx, int dy, int dw, int dh,
                           VkImageLayout final, VkPipelineStageFlags final_stage)
{
    static VkSurf aa, up;               /* FXAA'd source; EASU output */

    if (fsr_on() && dh > (int)s->ph) {
        VkImageView src = s->view;
        VkExtent2D sext = { s->pw, s->ph };
        if (fxaa_on() && pp_target(&aa, s->pw, s->ph, 0) &&
            pp_pass(PP_FXAA, s->view, s->pw, s->ph, aa.image, aa.view, PP_FMT, sext,
                    0, 0, (int)s->pw, (int)s->ph, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT))
            src = aa.view;
        if (pp_target(&up, ext.width, ext.height, 0) &&
            pp_pass(PP_EASU, src, s->pw, s->ph, up.image, up.view, PP_FMT, ext,
                    dx, dy, dw, dh, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) &&
            pp_pass(PP_RCAS, up.view, ext.width, ext.height, dst, dview, fmt, ext,
                    dx, dy, dw, dh, final, final_stage))
            return 1;
    }
    if (fxaa_on())
        return pp_pass(PP_FXAA, s->view, s->pw, s->ph, dst, dview, fmt, ext,
                       dx, dy, dw, dh, final, final_stage);
    return 0;
}

/* RECOMP_GL_DUMP while headless: the FXAA'd frame too, at the surface's
 * size (<prefix>NNNNN_fxaa.bmp), to check the pass without a window. */
static void dump_fxaa(VkSurf *s, const char *path)
{
    static VkSurf t;
    if (pp_target(&t, s->pw, s->ph, VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        VkExtent2D ext = { t.pw, t.ph };
        if (pp_pass(PP_FXAA, s->view, s->pw, s->ph, t.image, t.view, PP_FMT, ext, 0, 0,
                    (int)t.pw, (int)t.ph, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT))
            dump_surface(&t, path);
    }
}

static void present_rect(VkSurf *s, float ww, float wh, int *dx, int *dy, int *dw, int *dh);

/* RECOMP_VK_DUMP_PRESENT=<w>x<h> while headless: the frame as it would be
 * presented on a w x h screen (fill, FXAA, FSR), as
 * <prefix>NNNNN_present.bmp -- the Steam Deck's 1280x800 without one. */
static void dump_present(VkSurf *s, const char *path, uint32_t w, uint32_t h)
{
    static VkSurf t;
    int dx, dy, dw, dh;
    if (!pp_target(&t, w, h, VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return;
    present_rect(s, (float)w, (float)h, &dx, &dy, &dw, &dh);
    {
        VkExtent2D ext = { w, h };
        if (present_picture(s, t.image, t.view, PP_FMT, ext, dx, dy, dw, dh,
                            VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT))
            dump_surface(&t, path);
    }
}

/* The host's per-frame hook (switch_saltynx.c: the frame rate for SaltyNX
 * overlays), with the rendered picture's size. Weak and undefined
 * elsewhere: the call is skipped. */
extern void nv2a_host_frame_presented(uint32_t width, uint32_t height) __attribute__((weak));

/* Asynchronous present (RECOMP_VK_ASYNC_PRESENT=0/1; on by default on the
 * Switch): NVK's Switch WSI waits for the GPU to finish the frame inside
 * vkQueuePresentKHR, which held the executor -- the title's pushbuffer --
 * for that long every frame. A worker thread presents instead while the
 * next frame is recorded. One present at a time; the queue and the
 * swapchain are externally synchronized, so present_drain() waits for it
 * before any other queue or swapchain call (acquire, submit, wait idle). */
static struct {
    pthread_mutex_t m;
    pthread_cond_t  c;
    pthread_t       t;
    int             on, pending, done;
    uint32_t        idx, pw, ph;
    VkResult        result;
} s_pres = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };

static void *present_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&s_pres.m);
    for (;;) {
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        uint32_t idx;
        VkResult r;
        while (!s_pres.pending || s_pres.done)
            pthread_cond_wait(&s_pres.c, &s_pres.m);
        idx = s_pres.idx;
        pthread_mutex_unlock(&s_pres.m);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &s_sc_rendered[idx];
        pi.swapchainCount = 1;
        pi.pSwapchains = &s_swapchain;
        pi.pImageIndices = &idx;
        r = vkQueuePresentKHR(s_queue, &pi);
        pthread_mutex_lock(&s_pres.m);
        s_pres.result = r;
        s_pres.done = 1;
        pthread_cond_broadcast(&s_pres.c);
    }
    return NULL;
}

static void present_result(VkResult r, uint32_t pw, uint32_t ph)
{
    if (nv2a_host_frame_presented)
        nv2a_host_frame_presented(pw, ph);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
        vkDeviceWaitIdle(s_dev);
        create_swapchain();
    }
}

static void present_drain(void)
{
    VkResult r;
    uint32_t pw, ph;
    if (!s_pres.on)
        return;
    pthread_mutex_lock(&s_pres.m);
    if (!s_pres.pending) {
        pthread_mutex_unlock(&s_pres.m);
        return;
    }
    while (!s_pres.done)
        pthread_cond_wait(&s_pres.c, &s_pres.m);
    r = s_pres.result;
    pw = s_pres.pw; ph = s_pres.ph;
    s_pres.pending = s_pres.done = 0;
    pthread_mutex_unlock(&s_pres.m);
    present_result(r, pw, ph);
}

static void present_image(uint32_t idx, uint32_t pw, uint32_t ph)
{
    static int init;
    if (!init) {
        const char *e = getenv("RECOMP_VK_ASYNC_PRESENT");
#if defined(__SWITCH__)
        int want = !(e && *e == '0');
#else
        int want = e && *e == '1';
#endif
        pthread_attr_t at;
        init = 1;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 1u << 20);
        s_pres.on = want && pthread_create(&s_pres.t, &at, present_thread, NULL) == 0;
        pthread_attr_destroy(&at);
        fprintf(stderr, "  [VK] present on %s\n", s_pres.on ? "a worker thread" : "the executor");
    }
    if (s_pres.on) {
        pthread_mutex_lock(&s_pres.m);
        s_pres.idx = idx; s_pres.pw = pw; s_pres.ph = ph;
        s_pres.pending = 1;
        s_pres.done = 0;
        pthread_cond_broadcast(&s_pres.c);
        pthread_mutex_unlock(&s_pres.m);
    } else {
        VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &s_sc_rendered[idx];
        pi.swapchainCount = 1;
        pi.pSwapchains = &s_swapchain;
        pi.pImageIndices = &idx;
        present_result(vkQueuePresentKHR(s_queue, &pi), pw, ph);
    }
}

static void vk_flip(void)
{
    static int dump_every = -1;
    static char dump_prefix[256];
    VkSurf *s = s_last;
    uint32_t idx = 0;
    int have_image = 0;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT |
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

    if (!ready())
        return;
    pend_flush();
    neon_flush();
    if (neon_on())
        neon_stats();
    if (s_rep_init && s_frame % 600 == 0 && s_frame) {
        uint32_t k, ready = 0, failed = 0, wait = 0;
        for (k = 0; k < REP_SIZE; k++)
            if (s_rep[k].id >= 0) {
                ready += s_rep[k].state == 2;
                failed += s_rep[k].state == 3;
                wait += s_rep[k].state == 1;
            }
        fprintf(stderr, "  [VK] texture pack: %u replacements in memory (%llu MB), %u loading, %u unusable\n",
                ready, (unsigned long long)(s_rep_bytes >> 20), wait, failed);
    }
    if (soft_on() && s_frame % 600 == 0 && s_frame) {
        fprintf(stderr, "  [VK] soft volumes: %u in 600 frames\n", s_soft_runs);
        s_soft_runs = 0;
    }
    s_frame++;
    if (s_inst_alt)
        s_inst_on = s_frame & 1;
    {
        static int st = -1;
        static uint32_t st_frame;
        if (st < 0) {
            const char *e = getenv("RECOMP_DRAW_STATS");
            st = e && *e == '1';
        }
        if (st && s_frame - st_frame >= 300) {
            uint32_t nf = s_frame - st_frame;
            fprintf(stderr, "[vk] per frame: %u draws -> %u draw calls (%u instances appended);"
                    " barriers %u full, %u gfx, %u skipped; uniforms %u reused, %u new;"
                    " constants %u reused; descriptors %u pushed, %u kept;"
                    " %u draws sampled their own target in %u frames\n",
                    s_st_draws / nf, s_st_calls / nf, s_st_inst / nf,
                    s_st_bar_full / nf, s_st_bar_gfx / nf, s_st_bar_skip / nf,
                    s_st_uhit / nf, s_st_umiss / nf, s_st_chit / nf,
                    s_st_desc / nf, s_st_desc_saved / nf, s_st_self, nf);
            s_st_self = 0;
            s_st_draws = s_st_calls = s_st_inst = 0;
            s_st_bar_full = s_st_bar_gfx = s_st_bar_skip = 0;
            s_st_uhit = s_st_umiss = s_st_chit = s_st_desc = s_st_desc_saved = 0;
            st_frame = s_frame;
        }
    }
    {
        static uint64_t last_ns, window_ns;
        static int lines;
        uint64_t now = hz_now();
        if (last_ns) {
            uint64_t dt = now - last_ns;
            if (now - window_ns > 10000000000ull) { window_ns = now; lines = 0; }
            if (dt > 50000000ull && lines++ < 30)
                fprintf(stderr, "[hitch] frame %u: %.0f ms -- %u programs compiled (%.0f ms),"
                        " %u textures %.1f MB (%.0f ms), %u draws\n", s_frame, dt / 1e6,
                        s_hz_progs, s_hz_prog_ns / 1e6, s_hz_texs,
                        s_hz_tex_bytes / 1048576.0, s_hz_tex_ns / 1e6, s_hz_draws);
        }
        last_ns = now;
        s_hz_progs = s_hz_texs = s_hz_draws = 0;
        s_hz_prog_ns = s_hz_tex_ns = s_hz_tex_bytes = 0;
    }
    {
        static int on = -1;
        static uint32_t last_frame;
        static struct timespec last;
        struct timespec now;
        if (on < 0) {
            const char *e = getenv("RECOMP_FPS_LOG");
            on = e && *e == '1';
            clock_gettime(CLOCK_MONOTONIC, &last);
        }
        if (on) {
            double dt;
            clock_gettime(CLOCK_MONOTONIC, &now);
            dt = (double)(now.tv_sec - last.tv_sec) + (now.tv_nsec - last.tv_nsec) / 1e9;
            if (dt >= 10.0) {
                extern void xbox_vblank_report(double, char *, size_t);
                char vb[128];
                xbox_vblank_report(dt, vb, sizeof vb);
                fprintf(stderr, "[fps] %.1f fps (frame %u), %s\n",
                        (s_frame - last_frame) / dt, s_frame, vb);
                last_frame = s_frame;
                last = now;
            }
        }
    }
    if (dump_every < 0) {
        const char *dd = getenv("RECOMP_GL_DUMP");
        dump_every = 0;
        if (dd && *dd) {
            const char *comma = strchr(dd, ',');
            size_t nn = comma ? (size_t)(comma - dd) : strlen(dd);
            if (nn >= sizeof dump_prefix) nn = sizeof dump_prefix - 1;
            memcpy(dump_prefix, dd, nn);
            dump_prefix[nn] = 0;
            dump_every = comma ? atoi(comma + 1) : 60;
            if (dump_every <= 0) dump_every = 60;
        }
    }
    end_rendering();
    s_rt = NULL;
    s_rt_depth = NULL;
    {
        int pct = nv2a_vk_scale_pct;
        double k = pct < 50 ? 0.0 : pct > 400 ? 4.0 : pct / 100.0;
        int sq = s_square_env && nv2a_vk_square;
        if (!(k > 0.0))
            k = s_scale;
        if (k != s_scale || sq != s_square) {
            s_square = sq;
            rescale_surfaces(k);
        }
    }
    if (s && s_drew_any && dump_every && ((s_frame % (uint32_t)dump_every) == 0
                                          || (s_inst_alt && s_frame % (uint32_t)dump_every == 1))) {
        char path[320];
        snprintf(path, sizeof path, "%s%05u.bmp", dump_prefix, s_frame);
        dump_surface(s, path);
        if (getenv("RECOMP_VK_DUMP_ALL")) {     /* every surface, as <prefix><frame>_<va>.bmp */
            int si;
            for (si = 0; si < VK_MAX_SURF; si++)
                if (s_surf[si].image && &s_surf[si] != s) {
                    snprintf(path, sizeof path, "%s%05u_%08X.bmp", dump_prefix, s_frame, s_surf[si].va);
                    barrier_all();
                    dump_surface(&s_surf[si], path);
                }
        }
        if (s_headless && fxaa_on()) {
            snprintf(path, sizeof path, "%s%05u_fxaa.bmp", dump_prefix, s_frame);
            barrier_all();
            dump_fxaa(s, path);
        }
        if (s_headless) {
            const char *e = getenv("RECOMP_VK_DUMP_PRESENT");
            unsigned pw, ph;
            if (e && sscanf(e, "%ux%u", &pw, &ph) == 2 && pw && ph && pw <= 8192 && ph <= 8192) {
                snprintf(path, sizeof path, "%s%05u_present.bmp", dump_prefix, s_frame);
                barrier_all();
                dump_present(s, path, pw, ph);
            }
        }
    }
    barrier_all();

    VT("flip %u: surface %08X drew %d, acquiring\n", s_frame, s ? s->va : 0, s_drew_any);
    present_drain();
    if (!s_headless && s_sc_resize) {
        /* The window changed size (fullscreen toggle, Desktop Mode): Wayland
         * never reports the swapchain out of date, so rebuild it here. */
        s_sc_resize = 0;
        vkDeviceWaitIdle(s_dev);
        create_swapchain();
    }
    if (!s_headless) {
        VkResult rr = vkAcquireNextImageKHR(s_dev, s_swapchain, UINT64_MAX, s_f->acquired,
                                            VK_NULL_HANDLE, &idx);
        if (rr == VK_ERROR_OUT_OF_DATE_KHR) {
            vkDeviceWaitIdle(s_dev);
            create_swapchain();
        } else if (rr == VK_SUCCESS || rr == VK_SUBOPTIMAL_KHR) {
            VkImage dst = s_sc_images[idx];
            VT("flip %u: acquired image %u\n", s_frame, idx);
            VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            VkImageSubresourceRange rg = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkClearColorValue black = { { 0, 0, 0, 1 } };
            int dw = 0, dh = 0, dx = 0, dy = 0;
            have_image = 1;
            if (s && s_drew_any)
                present_rect(s, (float)s_sc_extent.width, (float)s_sc_extent.height,
                             &dx, &dy, &dw, &dh);
            if (dw > 0 && dh > 0
                && present_picture(s, dst, s_sc_views[idx], s_sc_format, s_sc_extent, dx, dy, dw, dh,
                                   VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                   VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT))
                goto presented;
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = dst;
            b.subresourceRange = rg;
            vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &b);
            vkCmdClearColorImage(s_cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rg);
            if (dw > 0 && dh > 0) {
                VkImageBlit bl;
                VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 1, &mb, 0, NULL, 0, NULL);
                memset(&bl, 0, sizeof bl);
                bl.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                bl.srcSubresource.layerCount = 1;
                bl.srcOffsets[1].x = (int32_t)s->pw;
                bl.srcOffsets[1].y = (int32_t)s->ph;
                bl.srcOffsets[1].z = 1;
                bl.dstSubresource = bl.srcSubresource;
                bl.dstOffsets[0].x = dx;
                bl.dstOffsets[0].y = dy;
                bl.dstOffsets[1].x = dx + dw;
                bl.dstOffsets[1].y = dy + dh;
                bl.dstOffsets[1].z = 1;
                /* Wider than the screen (RECOMP_PRESENT_FILL): blit the part
                 * that shows; blit offsets must stay inside both images. */
                if (dx < 0) {
                    int32_t cut = (int32_t)((int64_t)s->pw * -dx / dw);
                    bl.srcOffsets[0].x = cut;
                    bl.srcOffsets[1].x = (int32_t)s->pw - cut;
                    bl.dstOffsets[0].x = 0;
                    bl.dstOffsets[1].x = (int32_t)s_sc_extent.width;
                }
                vkCmdBlitImage(s_cb, s->image, VK_IMAGE_LAYOUT_GENERAL, dst,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
            }
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = 0;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            vkCmdPipelineBarrier(s_cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        presented:;
        }
    }
    VT("flip %u: submit (image %d)\n", s_frame, have_image);
    vkEndCommandBuffer(s_cb);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cb;
    if (have_image) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &s_f->acquired;
        si.pWaitDstStageMask = &ws;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &s_sc_rendered[idx];
    }
    if (vkQueueSubmit(s_queue, 1, &si, s_f->fence) != VK_SUCCESS)
        LOGE("vkQueueSubmit failed\n");
    s_f->submitted = 1;
    if (have_image) {
        VT("flip %u: vkQueuePresentKHR\n", s_frame);
        present_image(idx, s && s_drew_any ? s->pw : 0, s && s_drew_any ? s->ph : 0);
    }
    {
        static uint64_t last_save;
        uint64_t now = hz_now();
        if (s_pipes_unsaved && now - last_save > 20000000000ull) {
            last_save = now;
            pcache_save();
        }
    }
    VT("flip %u: presented, waiting for frame slot\n", s_frame);
    s_fi = (s_fi + 1) % VK_FRAMES;
    frame_begin();
    VT("flip %u: next frame recording\n", s_frame);
    s_dyn_valid = 0;
#if !defined(__SWITCH__)
    if (s_win) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            /* Closing the window (or Steam's Exit Game) ends the process;
             * the title keeps nothing in memory that is not on disk. */
            if (e.type == SDL_QUIT) {
                fprintf(stderr, "[vk] window closed, exiting\n");
                exit(0);
            }
            if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED)
                s_sc_resize = 1;
            if (e.type == SDL_KEYDOWN && !e.key.repeat
                    && (e.key.keysym.sym == SDLK_F11
                        || (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT)))) {
                int full = (SDL_GetWindowFlags(s_win) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
                SDL_SetWindowFullscreen(s_win, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                SDL_ShowCursor(full ? SDL_ENABLE : SDL_DISABLE);
            }
        }
    }
#endif
}

static void vk_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    (void)s; (void)b;                        /* draw_raw handles every batch */
}

static const Nv2aBackend s_backend = {
    vk_clear,
    vk_draw,
    vk_flip,
    vk_draw_raw,
    NV2A_BACKEND_RAW_DIRECT,
};

void nv2a_vk_install(void)
{
    nv2a_backend_register(&s_backend);
    fprintf(stderr, "[BOOT] NV2A Vulkan renderer registered\n");
}
