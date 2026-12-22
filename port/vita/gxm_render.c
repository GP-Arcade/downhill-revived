/* The PS Vita renderer: dhd_render.h's device, texture and native-renderer functions on SceGxm, so
   the shared C front end (port/gs/native_core.inc, gpu_rust.c) draws on the Vita unchanged. The
   desktop and phone builds have the Rust/wgpu library behind the same header.

   What it does:
   - every colour surface is linear A8B8G8R8 in CDRAM and every depth surface linear DF32 (both kept
     between scenes), so the GS's render-to-texture, depth and CPU uploads work on the surface memory
     directly;
   - DRAW records run gxm_shaders.h's draw program; the blend key's D3D11 factors map to GXM's, and
     the blends GXM has no constant or second source for draw in two passes as render.rs's
     draw_passes does (RGB with As / 128 or the FIX constant as the source alpha, then alpha only);
   - COPY is a GPU blit (through a scratch surface when source and target are the same);
     IMPORT and ALPHA_UPLOAD write the surface memory on the CPU after the GPU has finished with it;
   - the scanout draws the display surface into the display picture, and the present stretches the
     picture onto the 960 x 544 screen.
   Not yet: palette conversions of render targets (DhdrConvert), texture packs, translated VU1
   meshes (the Vita build keeps Native VU off), the exact renderer. Each logs once when asked for.

   Shaders compile on the Vita with libshacccg.suprx (ur0:data/libshacccg.suprx) and are cached in
   GXM_DATA "/shader_cache". GPL-3.0-or-later. */
#include <psp2/gxm.h>
#include <psp2/display.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <vitashark.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dhd_render.h"
#include "gxm_render.h"
#include "gxm_shaders.h"

#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define DISPLAY_W 960
#define DISPLAY_H 544
#define DISPLAY_STRIDE 1024
#define DISPLAY_BUFFERS 3
#define MAX_SURFACES 48
#define SCRATCH_SURFACE MAX_SURFACES        /* the self-copy's scratch, after the 48 */
#define FRAMES 3                            /* ring slots: frames the GPU may still be reading */
#define RING_BYTES (6u << 20)               /* vertices and blit rectangles, per slot */
#define CDRAM_POOL (64u << 20)
#define MAIN_POOL (64u << 20)

/* ---------------- log ---------------- */

static SceUID log_fd = -1;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
void gxm_log(const char *format, ...) {
    char line[512];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof line - 1, format, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    pthread_mutex_lock(&log_lock);
    if (log_fd < 0) {
        sceIoMkdir(GXM_DATA, 0777);
        log_fd = sceIoOpen(GXM_DATA "/gxm.log", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    }
    if (log_fd >= 0) sceIoWrite(log_fd, line, n);
    pthread_mutex_unlock(&log_lock);
}
#ifndef DHD_VITA_GAME   /* the game's app has port/gs/gpu_rust.c's, into dhd.log */
void dhd_host_log(const char *line, size_t bytes) { gxm_log("%.*s", (int)bytes, line); }
#endif

/* A GXM call's failure, logged for the first 8 failures of each call site. */
#define GXM_CHECK(call) do { int r_ = (call); if (r_ < 0) gxm_check_failed(#call, __LINE__, r_); } while (0)
static void gxm_check_failed(const char *what, int line, int r) {
    static unsigned short counts[2048];
    if (line < 2048 && counts[line]++ >= 8) return;
    gxm_log("gxm: line %d: %.80s returned 0x%08X", line, what, (unsigned)r);
}

static void log_once(unsigned *seen, unsigned bit, const char *what) {
    if (*seen & bit) return;
    *seen |= bit;
    gxm_log("gxm: not supported yet (logged once): %s", what);
}
static unsigned unsupported_seen;

/* ---------------- GPU memory: two pools with a first-fit allocator ---------------- */

typedef struct Block { uint32_t at, size; struct Block *next; } Block;
typedef struct Pool {
    const char *name;
    uint8_t *base;
    uint32_t size, used, peak;
    Block *free_list;
    pthread_mutex_t lock;
} Pool;
static Pool cdram = { "cdram", 0, 0, 0, 0, 0, PTHREAD_MUTEX_INITIALIZER };
static Pool mainmem = { "main", 0, 0, 0, 0, 0, PTHREAD_MUTEX_INITIALIZER };

static int pool_create(Pool *p, SceKernelMemBlockType type, uint32_t size, uint32_t granule) {
    size = ALIGN(size, granule);
    SceUID uid = sceKernelAllocMemBlock(p->name, type, size, NULL);
    if (uid < 0) { gxm_log("gxm: %s pool of %u MiB refused (0x%08X)", p->name, size >> 20, uid); return 0; }
    void *base = NULL;
    sceKernelGetMemBlockBase(uid, &base);
    if (sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE) < 0) {
        gxm_log("gxm: %s pool not mapped for the GPU", p->name);
        return 0;
    }
    p->base = base;
    p->size = size;
    p->free_list = malloc(sizeof(Block));
    p->free_list->at = 0;
    p->free_list->size = size;
    p->free_list->next = NULL;
    return 1;
}

static void *pool_alloc(Pool *p, uint32_t size, uint32_t align) {
    size = ALIGN(size, 256);
    pthread_mutex_lock(&p->lock);
    for (Block **link = &p->free_list; *link; link = &(*link)->next) {
        Block *b = *link;
        uint32_t at = ALIGN(b->at, align), pad = at - b->at;
        if (b->size < pad + size) continue;
        /* split: the padding stays free in front, the rest behind */
        uint32_t rest = b->size - pad - size;
        if (pad) {
            b->size = pad;
            if (rest) {
                Block *r = malloc(sizeof(Block));
                r->at = at + size; r->size = rest; r->next = b->next;
                b->next = r;
            }
        } else if (rest) {
            b->at = at + size; b->size = rest;
        } else {
            *link = b->next;
            free(b);
        }
        p->used += size;
        if (p->used > p->peak) p->peak = p->used;
        pthread_mutex_unlock(&p->lock);
        return p->base + at;
    }
    pthread_mutex_unlock(&p->lock);
    gxm_log("gxm: %s pool full: %u bytes asked, %u of %u in use", p->name, size, p->used, p->size);
    return NULL;
}

static void pool_free(Pool *p, void *ptr, uint32_t size) {
    if (!ptr) return;
    size = ALIGN(size, 256);
    uint32_t at = (uint32_t)((uint8_t *)ptr - p->base);
    pthread_mutex_lock(&p->lock);
    Block **link = &p->free_list;
    while (*link && (*link)->at < at) link = &(*link)->next;
    Block *b = malloc(sizeof(Block));
    b->at = at; b->size = size; b->next = *link;
    *link = b;
    /* merge with the next, then with the previous */
    if (b->next && b->at + b->size == b->next->at) {
        Block *n = b->next;
        b->size += n->size; b->next = n->next; free(n);
    }
    for (Block *prev = p->free_list; prev && prev != b; prev = prev->next)
        if (prev->next == b && prev->at + prev->size == b->at) {
            prev->size += b->size; prev->next = b->next; free(b);
            break;
        }
    p->used -= size;
    pthread_mutex_unlock(&p->lock);
}

/* USSE (shader code) memory, mapped once for the shader patcher. */
static void *usse_alloc(uint32_t size, uint32_t *offset, int fragment) {
    size = ALIGN(size, 4096);
    SceUID uid = sceKernelAllocMemBlock(fragment ? "fusse" : "vusse", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, NULL);
    if (uid < 0) return NULL;
    void *base = NULL;
    sceKernelGetMemBlockBase(uid, &base);
    int r = fragment ? sceGxmMapFragmentUsseMemory(base, size, offset) : sceGxmMapVertexUsseMemory(base, size, offset);
    return r < 0 ? NULL : base;
}

/* ---------------- device ---------------- */

typedef struct DisplayData { void *address; } DisplayData;
static void display_callback(const void *callback_data) {
    const DisplayData *d = callback_data;
    SceDisplayFrameBuf fb;
    memset(&fb, 0, sizeof fb);
    fb.size = sizeof fb;
    fb.base = d->address;
    fb.pitch = DISPLAY_STRIDE;
    fb.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    fb.width = DISPLAY_W;
    fb.height = DISPLAY_H;
    sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
}

typedef struct Program {
    SceGxmShaderPatcherId id;
    const SceGxmProgram *gxp;
} Program;

static struct {
    int ready, failed;
    SceGxmContext *context;
    SceGxmShaderPatcher *patcher;
    SceGxmRenderTarget *display_target;
    void *display_data[DISPLAY_BUFFERS];
    SceGxmColorSurface display_surface[DISPLAY_BUFFERS];
    SceGxmSyncObject *display_sync[DISPLAY_BUFFERS];
    unsigned display_back, display_front;
    uint16_t *indices;                      /* 0..65535 for every draw */
    Program draw_v, rect_v, blit_f, scanout_f, present_f;
    SceGxmVertexProgram *draw_vp, *rect_vp;
    SceGxmFragmentProgram *blit_fp, *scanout_fp, *present_fp;
    volatile uint32_t *notify;              /* the GPU's frame counter */
    SceGxmTexture blank;                    /* bound for untextured draws: the draw program always samples */
    uint32_t submitted;                     /* frames ended */
    pthread_mutex_t gpu_lock;               /* the context: one thread at a time */
} dev = { .gpu_lock = PTHREAD_MUTEX_INITIALIZER };

static void *patcher_host_alloc(void *u, unsigned size) { (void)u; return malloc(size); }
static void patcher_host_free(void *u, void *mem) { (void)u; free(mem); }

/* ---------------- shaders: compile once, keep in the cache ---------------- */

static uint32_t fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

static const SceGxmProgram *cache_load(uint32_t hash) {
    char path[128];
    snprintf(path, sizeof path, GXM_DATA "/shader_cache/%08X.gxp", (unsigned)hash);
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return NULL;
    SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    void *data = size > 0 && size < (1 << 20) ? malloc((size_t)size) : NULL;
    if (data && sceIoRead(fd, data, (SceSize)size) != size) { free(data); data = NULL; }
    sceIoClose(fd);
    if (data && sceGxmProgramCheck(data) < 0) { free(data); data = NULL; }
    return data;
}

static void cache_save(uint32_t hash, const void *gxp, uint32_t size) {
    char path[128];
    sceIoMkdir(GXM_DATA "/shader_cache", 0777);
    snprintf(path, sizeof path, GXM_DATA "/shader_cache/%08X.gxp", (unsigned)hash);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    sceIoWrite(fd, gxp, size);
    sceIoClose(fd);
}

static int shark_ready = -1;
static void shark_log(const char *msg, shark_log_level level, int line) {
    gxm_log("cg %s line %d: %s", level == SHARK_LOG_ERROR ? "error" : level == SHARK_LOG_WARNING ? "warning" : "info", line, msg);
}

static int compile(Program *p, const char *name, const char *source, int fragment) {
    uint32_t hash = fnv1a(source) ^ (fragment ? 0x9E3779B9u : 0);
    const SceGxmProgram *gxp = cache_load(hash);
    if (!gxp) {
        if (shark_ready < 0) {
            /* The two places the shader compiler is installed (vitaGL looks in both, in this order). */
            static const char *paths[] = { "ur0:data/libshacccg.suprx", "ur0:data/external/libshacccg.suprx" };
            shark_ready = 0;
            for (unsigned i = 0; i < 2 && !shark_ready; i++) {
                int r = shark_init(paths[i]);
                shark_ready = r >= 0;
                gxm_log("gxm: libshacccg at %s: %s (0x%08X)", paths[i], shark_ready ? "loaded" : "not loaded", (unsigned)r);
            }
            if (shark_ready) shark_install_log_cb(shark_log);
            else gxm_log("gxm: libshacccg not found in ur0:data or ur0:data/external (needed for the first start)");
        }
        if (!shark_ready) return 0;
        /* vitaShaRK takes the source's length in *size and gives back the program's there */
        uint32_t size = (uint32_t)strlen(source);
        /* SHARK_OPT_DEFAULT, no fast maths, full precision, no fast int */
        SceGxmProgram *out = shark_compile_shader_extended(source, &size, fragment ? SHARK_FRAGMENT_SHADER : SHARK_VERTEX_SHADER,
                                                           SHARK_OPT_DEFAULT, SHARK_DISABLE, SHARK_DISABLE, SHARK_DISABLE);
        if (!out) { gxm_log("gxm: shader %s failed to compile", name); shark_clear_output(); return 0; }
        void *copy = malloc(size);
        memcpy(copy, out, size);
        shark_clear_output();
        cache_save(hash, copy, size);
        gxp = copy;
        gxm_log("gxm: shader %s compiled (%u bytes)", name, (unsigned)size);
    }
    p->gxp = gxp;
    if (sceGxmShaderPatcherRegisterProgram(dev.patcher, gxp, &p->id) < 0) {
        gxm_log("gxm: shader %s not registered", name);
        return 0;
    }
    return 1;
}

static const SceGxmProgramParameter *param(const Program *p, const char *name) {
    const SceGxmProgramParameter *r = sceGxmProgramFindParameterByName(p->gxp, name);
    if (!r) gxm_log("gxm: parameter %s missing", name);
    return r;
}

/* ---------------- the draw program's parameters ---------------- */

static struct {
    const SceGxmProgramParameter *blit_map, *blit_dim, *scan_display, *scan_dim;
} prm;

static int programs_create(void) {
    if (!compile(&dev.draw_v, "draw vertex", gxm_draw_vertex_cg, 0) ||
        !compile(&dev.rect_v, "rect vertex", gxm_rect_vertex_cg, 0) ||
        !compile(&dev.blit_f, "blit", gxm_blit_fragment_cg, 1) ||
        !compile(&dev.scanout_f, "scanout", gxm_scanout_fragment_cg, 1) ||
        !compile(&dev.present_f, "present", gxm_present_fragment_cg, 1))
        return 0;
    /* DhdrVertex: x y z s t q fog (7 floats), rgba (4 bytes): 32 bytes */
    SceGxmVertexAttribute a[3];
    memset(a, 0, sizeof a);
    a[0].streamIndex = 0; a[0].offset = 0; a[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; a[0].componentCount = 3;
    a[0].regIndex = sceGxmProgramParameterGetResourceIndex(param(&dev.draw_v, "aPosition"));
    a[1].streamIndex = 0; a[1].offset = 12; a[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; a[1].componentCount = 4;
    a[1].regIndex = sceGxmProgramParameterGetResourceIndex(param(&dev.draw_v, "aStqf"));
    a[2].streamIndex = 0; a[2].offset = 28; a[2].format = SCE_GXM_ATTRIBUTE_FORMAT_U8; a[2].componentCount = 4;
    a[2].regIndex = sceGxmProgramParameterGetResourceIndex(param(&dev.draw_v, "aColor"));
    SceGxmVertexStream s = { sizeof(DhdrVertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT };
    if (sceGxmShaderPatcherCreateVertexProgram(dev.patcher, dev.draw_v.id, a, 3, &s, 1, &dev.draw_vp) < 0) return 0;
    SceGxmVertexAttribute r[2];
    memset(r, 0, sizeof r);
    r[0].streamIndex = 0; r[0].offset = 0; r[0].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; r[0].componentCount = 2;
    r[0].regIndex = sceGxmProgramParameterGetResourceIndex(param(&dev.rect_v, "aPosition"));
    r[1].streamIndex = 0; r[1].offset = 8; r[1].format = SCE_GXM_ATTRIBUTE_FORMAT_F32; r[1].componentCount = 2;
    r[1].regIndex = sceGxmProgramParameterGetResourceIndex(param(&dev.rect_v, "aUv"));
    SceGxmVertexStream rs = { 16, SCE_GXM_INDEX_SOURCE_INDEX_16BIT };
    if (sceGxmShaderPatcherCreateVertexProgram(dev.patcher, dev.rect_v.id, r, 2, &rs, 1, &dev.rect_vp) < 0) return 0;
    const SceGxmProgram *rect = dev.rect_v.gxp;
    if (sceGxmShaderPatcherCreateFragmentProgram(dev.patcher, dev.blit_f.id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 SCE_GXM_MULTISAMPLE_NONE, NULL, rect, &dev.blit_fp) < 0 ||
        sceGxmShaderPatcherCreateFragmentProgram(dev.patcher, dev.scanout_f.id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 SCE_GXM_MULTISAMPLE_NONE, NULL, rect, &dev.scanout_fp) < 0 ||
        sceGxmShaderPatcherCreateFragmentProgram(dev.patcher, dev.present_f.id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                 SCE_GXM_MULTISAMPLE_NONE, NULL, rect, &dev.present_fp) < 0)
        return 0;
    prm.blit_map = param(&dev.blit_f, "uMap");
    prm.blit_dim = param(&dev.blit_f, "uSrcDim");
    prm.scan_display = param(&dev.scanout_f, "uDisplay");
    prm.scan_dim = param(&dev.scanout_f, "uSrcDim");
    return 1;
}

/* ---------------- the frame ring: vertices the GPU reads this frame ---------------- */

static struct { uint8_t *base[FRAMES]; uint32_t used; unsigned slot; } ring;

static void *ring_alloc(uint32_t bytes) {
    bytes = ALIGN(bytes, 16);
    if (ring.used + bytes > RING_BYTES) {
        log_once(&unsupported_seen, 1, "a frame's vertices passed the ring's 6 MiB (the draw is dropped)");
        return NULL;
    }
    void *p = ring.base[ring.slot] + ring.used;
    ring.used += bytes;
    return p;
}

/* The GPU has finished frame `frame` (1-based count of ended frames). */
static int frame_done(uint32_t frame) { return (int32_t)(*dev.notify - frame) >= 0; }
static void wait_frame(uint32_t frame) {
    while (!frame_done(frame)) sceKernelDelayThread(200);
}

/* ---------------- deferred frees: memory the GPU may still read ---------------- */

typedef struct Deferred { Pool *pool; void *ptr; uint32_t size, frame; struct Deferred *next; } Deferred;
static Deferred *deferred;
static pthread_mutex_t deferred_lock = PTHREAD_MUTEX_INITIALIZER;

static void defer_free(Pool *p, void *ptr, uint32_t size) {
    Deferred *d = malloc(sizeof *d);
    d->pool = p; d->ptr = ptr; d->size = size;
    pthread_mutex_lock(&deferred_lock);
    d->frame = dev.submitted + 1;           /* safe once the frame being recorded has finished */
    d->next = deferred;
    deferred = d;
    pthread_mutex_unlock(&deferred_lock);
}

static void deferred_collect(void) {
    pthread_mutex_lock(&deferred_lock);
    for (Deferred **link = &deferred; *link;) {
        Deferred *d = *link;
        if (frame_done(d->frame)) {
            *link = d->next;
            pool_free(d->pool, d->ptr, d->size);
            free(d);
        } else {
            link = &d->next;
        }
    }
    pthread_mutex_unlock(&deferred_lock);
}

/* ---------------- device functions (dhd_render.h) ---------------- */

int dhdr_device_init(const DhdrDeviceDesc *d) {
    (void)d;
    if (dev.ready) return 1;
    if (dev.failed) return 0;
    dev.failed = 1;
    SceGxmInitializeParams ip;
    memset(&ip, 0, sizeof ip);
    ip.flags = 0;
    ip.displayQueueMaxPendingCount = DISPLAY_BUFFERS - 1;
    ip.displayQueueCallback = display_callback;
    ip.displayQueueCallbackDataSize = sizeof(DisplayData);
    ip.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    int r = sceGxmInitialize(&ip);
    if (r < 0) { gxm_log("gxm: sceGxmInitialize 0x%08X", r); return 0; }
    if (!pool_create(&cdram, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, CDRAM_POOL, 256 * 1024) ||
        !pool_create(&mainmem, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, MAIN_POOL, 4096))
        return 0;
    /* the context */
    void *vdm = pool_alloc(&mainmem, SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE, 4096);
    void *vring = pool_alloc(&mainmem, SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE, 4096);
    void *fring = pool_alloc(&mainmem, SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE, 4096);
    uint32_t fusse_offset = 0;
    void *fusse = usse_alloc(SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE, &fusse_offset, 1);
    SceGxmContextParams cp;
    memset(&cp, 0, sizeof cp);
    cp.hostMem = malloc(SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE);
    cp.hostMemSize = SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE;
    cp.vdmRingBufferMem = vdm; cp.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
    cp.vertexRingBufferMem = vring; cp.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
    cp.fragmentRingBufferMem = fring; cp.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferMem = fusse; cp.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
    cp.fragmentUsseRingBufferOffset = fusse_offset;
    if (!vdm || !vring || !fring || !fusse || (r = sceGxmCreateContext(&cp, &dev.context)) < 0) {
        gxm_log("gxm: context 0x%08X", r);
        return 0;
    }
    /* the shader patcher */
    const uint32_t patcher_buffer = 64 * 1024, patcher_usse = 64 * 1024;
    uint32_t vusse_offset = 0, fusse2_offset = 0;
    SceGxmShaderPatcherParams pp;
    memset(&pp, 0, sizeof pp);
    pp.hostAllocCallback = patcher_host_alloc;
    pp.hostFreeCallback = patcher_host_free;
    pp.bufferMem = pool_alloc(&mainmem, patcher_buffer, 4096);
    pp.bufferMemSize = patcher_buffer;
    pp.vertexUsseMem = usse_alloc(patcher_usse, &vusse_offset, 0);
    pp.vertexUsseMemSize = patcher_usse;
    pp.vertexUsseOffset = vusse_offset;
    pp.fragmentUsseMem = usse_alloc(patcher_usse, &fusse2_offset, 1);
    pp.fragmentUsseMemSize = patcher_usse;
    pp.fragmentUsseOffset = fusse2_offset;
    if ((r = sceGxmShaderPatcherCreate(&pp, &dev.patcher)) < 0) { gxm_log("gxm: patcher 0x%08X", r); return 0; }
    /* the screen */
    SceGxmRenderTargetParams tp;
    memset(&tp, 0, sizeof tp);
    tp.width = DISPLAY_W; tp.height = DISPLAY_H; tp.scenesPerFrame = 1;
    tp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE; tp.driverMemBlock = -1;
    if ((r = sceGxmCreateRenderTarget(&tp, &dev.display_target)) < 0) { gxm_log("gxm: screen target 0x%08X", r); return 0; }
    for (int i = 0; i < DISPLAY_BUFFERS; i++) {
        dev.display_data[i] = pool_alloc(&cdram, DISPLAY_STRIDE * DISPLAY_H * 4, 4096);
        if (!dev.display_data[i]) return 0;
        memset(dev.display_data[i], 0, DISPLAY_STRIDE * DISPLAY_H * 4);
        sceGxmColorSurfaceInit(&dev.display_surface[i], SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                               DISPLAY_W, DISPLAY_H, DISPLAY_STRIDE, dev.display_data[i]);
        sceGxmSyncObjectCreate(&dev.display_sync[i]);
    }
    /* indices 0..65534 (a multiple of 3 per chunk), the ring and the frame counter */
    dev.indices = pool_alloc(&mainmem, 65536 * 2, 4096);
    for (unsigned i = 0; i < 65536; i++) dev.indices[i] = (uint16_t)i;
    for (int i = 0; i < FRAMES; i++) {
        ring.base[i] = pool_alloc(&mainmem, RING_BYTES, 4096);
        if (!ring.base[i]) return 0;
    }
    /* An 8 x 8 transparent texture for draws without one. The draw program reads unit 0 on every
       pixel (its reads are outside branches), so unit 0 must always hold a real texture: on the Vita an
       unset unit points the GPU at address 0. */
    void *blank = pool_alloc(&cdram, 8 * 8 * 4, 256);
    if (!blank) return 0;
    memset(blank, 0, 8 * 8 * 4);
    GXM_CHECK(sceGxmTextureInitLinear(&dev.blank, blank, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, 8, 8, 1));
    dev.notify = sceGxmGetNotificationRegion();
    *dev.notify = 0;
    if (!programs_create()) { gxm_log("gxm: programs could not be made"); return 0; }
    dev.failed = 0;
    dev.ready = 1;
    gxm_log("gxm: ready (pools %u MiB CDRAM, %u MiB main)", CDRAM_POOL >> 20, MAIN_POOL >> 20);
    return 1;
}

const char *dhdr_adapter_name(void) { return dev.ready ? "PS Vita SGX543MP4+ (SceGxm)" : ""; }
uint32_t dhdr_device_features(void) { return dev.ready ? DHDR_FEAT_RENDER_PIPELINES : 0; }
const char *dhdr_version(void) { return "dhd_render 1.0 gxm (Vita)"; }
uint32_t dhdr_device_max_texture(void) { return 4096; }
int dhdr_device_lost(void) { return 0; }

/* ---------------- textures ---------------- */

struct DhdrTexture {
    volatile int refs;
    uint32_t w, h, bytes;
    void *data;
    SceGxmTexture gxm;
};

DhdrTexture *dhdr_texture_create(const uint32_t *rgba, uint32_t w, uint32_t h) {
    if (!dev.ready || !w || !h || w > 4096 || h > 4096) return NULL;
    uint32_t stride = ALIGN(w, 8), bytes = stride * h * 4;
    void *data = pool_alloc(&cdram, bytes, 256);
    if (!data) return NULL;
    for (uint32_t y = 0; y < h; y++) memcpy((uint8_t *)data + y * stride * 4, rgba + y * w, w * 4);
    DhdrTexture *t = calloc(1, sizeof *t);
    t->refs = 1; t->w = w; t->h = h; t->bytes = bytes; t->data = data;
    GXM_CHECK(sceGxmTextureInitLinear(&t->gxm, data, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, w, h, 1));
    GXM_CHECK(sceGxmTextureSetMinFilter(&t->gxm, SCE_GXM_TEXTURE_FILTER_POINT));
    GXM_CHECK(sceGxmTextureSetMagFilter(&t->gxm, SCE_GXM_TEXTURE_FILTER_POINT));
    sceGxmTextureSetUAddrMode(&t->gxm, SCE_GXM_TEXTURE_ADDR_CLAMP);
    sceGxmTextureSetVAddrMode(&t->gxm, SCE_GXM_TEXTURE_ADDR_CLAMP);
    return t;
}

DhdrTexture *dhdr_replace_create(const uint8_t *rgba_mips, uint32_t w, uint32_t h, uint32_t levels) {
    (void)rgba_mips; (void)w; (void)h; (void)levels;
    log_once(&unsupported_seen, 2, "texture packs");
    return NULL;
}

void dhdr_texture_retain(DhdrTexture *t) { if (t) __atomic_add_fetch(&t->refs, 1, __ATOMIC_ACQ_REL); }
void dhdr_texture_release(DhdrTexture *t) {
    if (!t || __atomic_sub_fetch(&t->refs, 1, __ATOMIC_ACQ_REL)) return;
    defer_free(&cdram, t->data, t->bytes);
    free(t);
}

/* ---------------- surfaces ---------------- */

typedef struct Surface {
    uint32_t scale, w, h, stride, depth, bytes;  /* w, h: pixels (scaled); stride: pixels */
    void *data;
    SceGxmRenderTarget *target;
    SceGxmColorSurface color;
    SceGxmDepthStencilSurface ds;
    SceGxmTexture tex;
} Surface;

struct DhdrNative {
    uint32_t flags;
    Surface surf[MAX_SURFACES + 1];
    /* the open scene */
    int scene_target, scene_depth;
    /* the display picture (the scanout's output) */
    Surface screen;
    int shown;
    uint32_t display_w, display_h;
    /* the Z probe */
    int zread_on;
    uint32_t zread_index, zread_rect[4], zread_frame;
    uint64_t zread_tag;
    int zread_new;
    /* the draw state last set in the open scene */
    const SceGxmFragmentProgram *fp;
    const SceGxmTexture *texture;
};

static void surface_release(Surface *s) {
    if (s->target) sceGxmDestroyRenderTarget(s->target);
    if (s->data) defer_free(&cdram, s->data, s->bytes);
    memset(s, 0, sizeof *s);
}

/* A surface of w x h pixels: colour A8B8G8R8 or depth DF32, linear, rows of `stride` pixels. */
static int surface_make(Surface *s, uint32_t scale, uint32_t w, uint32_t h, uint32_t depth) {
    Surface n;
    memset(&n, 0, sizeof n);
    n.scale = scale; n.depth = depth;
    n.w = ALIGN(w, 32); n.h = ALIGN(h, 32); n.stride = n.w;
    n.bytes = n.stride * n.h * 4;
    n.data = pool_alloc(&cdram, n.bytes, 4096);
    if (!n.data) return 0;
    memset(n.data, 0, n.bytes);
    if (depth) {
        sceGxmDepthStencilSurfaceInit(&n.ds, SCE_GXM_DEPTH_STENCIL_FORMAT_DF32, SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR,
                                      n.stride, n.data, NULL);
        sceGxmDepthStencilSurfaceSetForceLoadMode(&n.ds, SCE_GXM_DEPTH_STENCIL_FORCE_LOAD_ENABLED);
        sceGxmDepthStencilSurfaceSetForceStoreMode(&n.ds, SCE_GXM_DEPTH_STENCIL_FORCE_STORE_ENABLED);
    } else {
        sceGxmColorSurfaceInit(&n.color, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
                               SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
                               n.w, n.h, n.stride, n.data);
        /* plain linear: rows of n.w pixels (a multiple of 32, the same as GXM's ALIGN(w, 8)), so the
           present can set a filter; GXM refuses filters on strided textures */
        GXM_CHECK(sceGxmTextureInitLinear(&n.tex, n.data, SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR, n.w, n.h, 1));
        GXM_CHECK(sceGxmTextureSetMinFilter(&n.tex, SCE_GXM_TEXTURE_FILTER_POINT));
        GXM_CHECK(sceGxmTextureSetMagFilter(&n.tex, SCE_GXM_TEXTURE_FILTER_POINT));
        sceGxmTextureSetUAddrMode(&n.tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        sceGxmTextureSetVAddrMode(&n.tex, SCE_GXM_TEXTURE_ADDR_CLAMP);
        SceGxmRenderTargetParams tp;
        memset(&tp, 0, sizeof tp);
        tp.width = n.w; tp.height = n.h; tp.scenesPerFrame = 8;
        tp.multisampleMode = SCE_GXM_MULTISAMPLE_NONE; tp.driverMemBlock = -1;
        int r = sceGxmCreateRenderTarget(&tp, &n.target);
        if (r < 0) { gxm_log("gxm: surface target %ux%u 0x%08X", n.w, n.h, r); pool_free(&cdram, n.data, n.bytes); return 0; }
    }
    /* keep the old content where it overlaps (dhdr_native_surface grows surfaces) */
    if (s->data && s->depth == depth) {
        uint32_t rows = s->h < n.h ? s->h : n.h, cols = s->w < n.w ? s->w : n.w;
        for (uint32_t y = 0; y < rows; y++)
            memcpy((uint8_t *)n.data + y * n.stride * 4, (uint8_t *)s->data + y * s->stride * 4, cols * 4);
    }
    surface_release(s);
    *s = n;
    return 1;
}

DhdrNative *dhdr_native_create(uint32_t flags) {
    if (!dev.ready) return NULL;
    DhdrNative *n = calloc(1, sizeof *n);
    n->flags = flags;
    n->scene_target = n->scene_depth = -1;
    return n;
}

void dhdr_native_destroy(DhdrNative *n) {
    if (!n) return;
    for (int i = 0; i <= MAX_SURFACES; i++) surface_release(&n->surf[i]);
    surface_release(&n->screen);
    free(n);
}

int dhdr_native_surface(DhdrNative *n, uint32_t index, uint32_t scale, uint32_t w, uint32_t h, uint32_t depth,
                        uint32_t size_out[2]) {
    if (!n || index >= MAX_SURFACES || !scale) return 0;
    Surface *s = &n->surf[index];
    if (!s->data || s->scale != scale || s->depth != depth || s->w < w || s->h < h) {
        uint32_t nw = w, nh = h;
        if (s->data && s->depth == depth && s->scale == scale) { if (s->w > nw) nw = s->w; if (s->h > nh) nh = s->h; }
        if (!surface_make(s, scale, nw, nh, depth)) return 0;
    }
    size_out[0] = s->w;
    size_out[1] = s->h;
    return 1;
}

void dhdr_native_options(DhdrNative *n, uint32_t flags) { if (n) n->flags = (n->flags & ~DHDR_NATIVE_POINT_FILTER) | (flags & DHDR_NATIVE_POINT_FILTER); }

/* ---------------- scenes ---------------- */

static void scene_end(DhdrNative *n) {
    if (n->scene_target == -1) return;   /* -2 is the display picture's scene, ended here too */
    GXM_CHECK(sceGxmEndScene(dev.context, NULL, NULL));
    n->scene_target = n->scene_depth = -1;
    n->fp = NULL;
    n->texture = NULL;
}

static int scene_begin(DhdrNative *n, int target, int depth) {
    if (n->scene_target == target && n->scene_depth == depth) return 1;
    scene_end(n);
    Surface *t = target == -2 ? &n->screen : &n->surf[target];
    if (!t->data || t->depth || !t->target) return 0;
    Surface *d = depth >= 0 && n->surf[depth].data && n->surf[depth].depth ? &n->surf[depth] : NULL;
    if (d && (d->w < t->w || d->h < t->h)) d = NULL;  /* GXM wants the depth surface at least as large */
    int r = sceGxmBeginScene(dev.context, 0, t->target, NULL, NULL, NULL, &t->color, d ? &d->ds : NULL);
    if (r < 0) { gxm_log("gxm: begin scene 0x%08X", r); return 0; }
    n->scene_target = target;
    n->scene_depth = depth;
    sceGxmSetCullMode(dev.context, SCE_GXM_CULL_NONE);
    sceGxmSetViewport(dev.context, t->w * 0.5f, t->w * 0.5f, t->h * 0.5f, -(t->h * 0.5f), 0.0f, 1.0f);
    sceGxmSetViewportEnable(dev.context, SCE_GXM_VIEWPORT_ENABLED);
    return 1;
}

/* ---------------- draw state ---------------- */

static SceGxmBlendFactor gxm_factor(uint32_t d3d) {
    switch (d3d) {
    case 1: return SCE_GXM_BLEND_FACTOR_ZERO;
    case 2: return SCE_GXM_BLEND_FACTOR_ONE;
    case 5: case 14: return SCE_GXM_BLEND_FACTOR_SRC_ALPHA;           /* FIX: its constant is the source alpha */
    case 6: case 15: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return SCE_GXM_BLEND_FACTOR_DST_ALPHA;
    case 8: return SCE_GXM_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return SCE_GXM_BLEND_FACTOR_DST_COLOR;
    default: return SCE_GXM_BLEND_FACTOR_ONE;
    }
}
static SceGxmBlendFunc gxm_op(uint32_t d3d) {
    switch (d3d) {
    case 2: return SCE_GXM_BLEND_FUNC_SUBTRACT;
    case 3: return SCE_GXM_BLEND_FUNC_REVERSE_SUBTRACT;
    case 4: return SCE_GXM_BLEND_FUNC_MIN;
    case 5: return SCE_GXM_BLEND_FUNC_MAX;
    default: return SCE_GXM_BLEND_FUNC_ADD;
    }
}

/* A draw's specialisation (gxm_shaders.h, gxm_draw_fragment_cg): the parts of its state that pick
   code. Bits: 0 TEX, 1 BIL, 2-3 TFX, 4 TA, 5-8 ATST (0 off, else function + 1), 9 AINV, 10 FOG,
   11 P512, 12 ASC, 13 TEXA, 14 SCIS, 15-16 OUT. */
static uint32_t draw_spec(const DhdrCommand *k, const Surface *t, uint32_t out_mode) {
    const DhdrNativeConstants *c = &k->constants;
    uint32_t f = c->flags, spec = 0;
    if (f & 1) {
        spec |= 1;
        if (f & 32) spec |= 2;
        spec |= (f >> 2 & 3) << 2;
        if (f & 2) spec |= 16;
        if (f & 256) spec |= 1u << 13;
    }
    if (f & 64) {
        spec |= ((c->atst & 7) + 1) << 5;
        if (f & 128) spec |= 1u << 9;
    }
    if (f & 16) spec |= 1u << 10;
    if (f & 512) spec |= 1u << 11;
    if (f & 16384) spec |= 1u << 12;
    /* The region clip is exact on 32-pixel tile edges and the surface's own edges; elsewhere the
       pixels test the scissor themselves. */
    uint32_t T = t->scale ? t->scale : 1;
    int32_t x0 = k->scissor[0] * (int32_t)T, y0 = k->scissor[1] * (int32_t)T;
    int32_t x1 = k->scissor[2] * (int32_t)T, y1 = k->scissor[3] * (int32_t)T;
    int edge_ok = (x0 <= 0 || !(x0 & 31)) && (y0 <= 0 || !(y0 & 31)) &&
                  (x1 >= (int32_t)t->w || !(x1 & 31)) && (y1 >= (int32_t)t->h || !(y1 & 31));
    if (!edge_ok) spec |= 1u << 14;
    spec |= (out_mode & 3) << 15;
    return spec;
}

/* The specialised draw programs, compiled at first use (and cached on the memory card). */
typedef struct SpecSlot { uint32_t key; Program program; const SceGxmProgramParameter *draw; int failed; } SpecSlot;
static SpecSlot spec_table[512];
static unsigned spec_count;

static const SpecSlot *spec_program(uint32_t spec) {
    uint32_t key = spec | 1u << 31;
    unsigned h = (key * 2654435761u) >> 23;
    for (unsigned i = 0; i < 512; i++, h = (h + 1) & 511) {
        SpecSlot *slot = &spec_table[h];
        if (slot->key == key) return slot->failed ? NULL : slot;
        if (slot->key) continue;
        slot->key = key;
        static char source[sizeof gxm_draw_fragment_cg + 512];
        int n = snprintf(source, sizeof source,
                         "#define TEX %u\n#define BIL %u\n#define TFX %u\n#define TA %u\n#define ATST %u\n#define AINV %u\n"
                         "#define FOG %u\n#define P512 %u\n#define ASC %u\n#define TEXA %u\n#define SCIS %u\n#define OUT %u\n",
                         spec & 1, spec >> 1 & 1, spec >> 2 & 3, spec >> 4 & 1, spec >> 5 & 15, spec >> 9 & 1,
                         spec >> 10 & 1, spec >> 11 & 1, spec >> 12 & 1, spec >> 13 & 1, spec >> 14 & 1, spec >> 15 & 3);
        memcpy(source + n, gxm_draw_fragment_cg, sizeof gxm_draw_fragment_cg);
        char name[40];
        snprintf(name, sizeof name, "draw %05X", (unsigned)spec);
        if (!compile(&slot->program, name, source, 1)) { slot->failed = 1; return NULL; }
        spec_count++;
        /* Each program has its own parameter; a state that reads none of it has none. */
        slot->draw = sceGxmProgramFindParameterByName(slot->program.gxp, "uDraw");
        return slot;
    }
    log_once(&unsupported_seen, 64, "more than 512 draw states (the draw is dropped)");
    return NULL;
}

/* Fragment programs by specialisation, blend key (14 bits) and write mask (4 bits). */
typedef struct FpSlot { uint64_t key; SceGxmFragmentProgram *fp; } FpSlot;
static FpSlot fp_table[4096];

static SceGxmFragmentProgram *draw_program(uint32_t spec, uint32_t blend_key, uint32_t mask, const SceGxmProgramParameter **draw) {
    const SpecSlot *slot = spec_program(spec);
    if (!slot) return NULL;
    *draw = slot->draw;
    uint64_t key = 1ull << 63 | (uint64_t)spec << 18 | (blend_key & 0x3FFF) | mask << 14;
    unsigned h = (unsigned)(((key ^ (key >> 29)) * 0x9E3779B97F4A7C15ull) >> 52);
    for (unsigned i = 0; i < 4096; i++, h = (h + 1) & 4095) {
        if (fp_table[h].key == key) return fp_table[h].fp;
        if (fp_table[h].key) continue;
        const Program *program = &slot->program;
        SceGxmBlendInfo b;
        memset(&b, 0, sizeof b);
        b.colorMask = (mask & 1 ? SCE_GXM_COLOR_MASK_R : 0) | (mask & 2 ? SCE_GXM_COLOR_MASK_G : 0) |
                      (mask & 4 ? SCE_GXM_COLOR_MASK_B : 0) | (mask & 8 ? SCE_GXM_COLOR_MASK_A : 0);
        if (blend_key & 1) {
            b.colorFunc = gxm_op(blend_key >> 11 & 7);
            b.colorSrc = gxm_factor(blend_key >> 1 & 31);
            b.colorDst = gxm_factor(blend_key >> 6 & 31);
        } else {
            b.colorFunc = SCE_GXM_BLEND_FUNC_NONE;
            b.colorSrc = SCE_GXM_BLEND_FACTOR_ONE;
            b.colorDst = SCE_GXM_BLEND_FACTOR_ZERO;
        }
        b.alphaFunc = blend_key & 1 ? SCE_GXM_BLEND_FUNC_ADD : SCE_GXM_BLEND_FUNC_NONE;
        b.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        b.alphaDst = SCE_GXM_BLEND_FACTOR_ZERO;
        SceGxmFragmentProgram *fp = NULL;
        int r = sceGxmShaderPatcherCreateFragmentProgram(dev.patcher, program->id, SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
                                                         SCE_GXM_MULTISAMPLE_NONE, &b, dev.draw_v.gxp, &fp);
        if (r < 0) { gxm_log("gxm: fragment program %05X/%04X refused 0x%08X", (unsigned)spec, (unsigned)(blend_key | mask << 14), r); return NULL; }
        fp_table[h].key = key;
        fp_table[h].fp = fp;
        return fp;
    }
    return NULL;
}

static const SceGxmDepthFunc depth_funcs[8] = {
    SCE_GXM_DEPTH_FUNC_NEVER, SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_FUNC_GREATER_EQUAL, SCE_GXM_DEPTH_FUNC_GREATER,
    SCE_GXM_DEPTH_FUNC_EQUAL, SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_FUNC_ALWAYS, SCE_GXM_DEPTH_FUNC_ALWAYS };

/* The draw program's uniforms from a command's constants. out_mode: 0 A / 255, 1 A / 128, 2 FIX. */
static void draw_uniforms(const DhdrCommand *k, const Surface *t, const Surface *texsurf, const DhdrTexture *tex,
                          uint32_t out_mode, const SceGxmProgramParameter *draw_param) {
    if (!draw_param) return;   /* a program that reads no state (untextured, no test, no fog) */
    const DhdrNativeConstants *c = &k->constants;
    uint32_t f = c->flags, T = t->scale ? t->scale : 1;
    void *fb = NULL;
    GXM_CHECK(sceGxmReserveFragmentDefaultUniformBuffer(dev.context, &fb));
    float flags0[4] = { (float)(f & 1), (float)!!(f & 2), (float)(f >> 2 & 3), (float)!!(f & 32) };
    float flags1[4] = { (float)!!(f & 64), (float)(c->atst & 7), (float)!!(f & 128), (float)c->aref };
    float flags2[4] = { (float)!!(f & 16), (float)!!(f & 512), (float)!!(f & 16384), (float)!!(f & 256) };
    float fog[4] = { c->fog[0], c->fog[1], c->fog[2], c->texa_alpha };
    float texs[4] = { (float)c->tex_size[0], (float)c->tex_size[1], (float)c->tex_offset[0], (float)c->tex_offset[1] };
    float wrap[4] = { (float)c->wrap[0], (float)c->wrap[1], c->alpha_scale, (float)out_mode };
    float region[4] = { (float)c->region[0], (float)c->region[1], (float)c->region[2], (float)c->region[3] };
    uint32_t S = c->scale >> 8 & 255, E = c->scale >> 16 & 255;
    if (!S) S = texsurf ? texsurf->scale : 1;
    if (!E) E = T;
    float scale[4] = { (float)S, (float)E, (float)k->blend_fix / 128.0f, 0 };
    float tw = 1, th = 1;
    if (texsurf) { tw = (float)texsurf->w; th = (float)texsurf->h; }
    else if (tex) { tw = (float)tex->w; th = (float)tex->h; }
    float texdim[4] = { tw, th, 1.0f / tw, 1.0f / th };
    float scissor[4] = { (float)k->scissor[0] * T, (float)k->scissor[1] * T, (float)k->scissor[2] * T, (float)k->scissor[3] * T };
    float block[40];
    memcpy(block + 0, flags0, 16); memcpy(block + 4, flags1, 16); memcpy(block + 8, flags2, 16);
    memcpy(block + 12, fog, 16); memcpy(block + 16, texs, 16); memcpy(block + 20, wrap, 16);
    memcpy(block + 24, region, 16); memcpy(block + 28, scale, 16); memcpy(block + 32, texdim, 16);
    memcpy(block + 36, scissor, 16);
    GXM_CHECK(sceGxmSetUniformDataF(fb, draw_param, 0, 40, block));
}

/* native_vertex on the CPU while the vertices are copied for the GPU: GS pixels (x, y) to the
   target's NDC (target_w x target_h GS pixels), plus the scene-only offset; Z and the rest as they
   are. The snap of flag 1024 only applies above 1x, which the Vita doesn't use. */
static void draw_vertices(const DhdrVertex *v, uint32_t first, uint32_t count, float target_w, float target_h,
                          float offset_x, float offset_y) {
    count -= count % 3;
    float sx = 2.0f / target_w, sy = -2.0f / target_h, ox = offset_x - 1.0f, oy = offset_y + 1.0f;
    while (count) {
        uint32_t chunk = count > 65535 ? 65535 : count;
        DhdrVertex *copy = ring_alloc(chunk * sizeof(DhdrVertex));
        if (!copy) return;
        memcpy(copy, v + first, chunk * sizeof(DhdrVertex));
        for (uint32_t i = 0; i < chunk; i++) {
            copy[i].x = copy[i].x * sx + ox;
            copy[i].y = copy[i].y * sy + oy;
        }
        GXM_CHECK(sceGxmSetVertexStream(dev.context, 0, copy));
        GXM_CHECK(sceGxmDraw(dev.context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, dev.indices, chunk));
        first += chunk;
        count -= chunk;
    }
}

/* One pass of a draw: its program, depth state, region clip, uniforms and vertices. */
static void draw_pass(DhdrNative *n, const DhdrPicture *p, const DhdrCommand *k, uint32_t blend_key, uint32_t mask,
                      int depth_on, uint32_t depth_fn, int depth_write, uint32_t out_mode) {
    Surface *t = &n->surf[k->target];
    const SceGxmProgramParameter *draw_param = NULL;
    SceGxmFragmentProgram *fp = draw_program(draw_spec(k, t, out_mode), blend_key, mask, &draw_param);
    if (!fp) return;
    const Surface *texsurf = NULL;
    const DhdrTexture *tex = NULL;
    const SceGxmTexture *bind = NULL;
    if (k->constants.flags & 1) {
        if (k->texture) { tex = k->texture; bind = &tex->gxm; }
        else if (k->texture_surface >= 0 && n->surf[k->texture_surface].data && !n->surf[k->texture_surface].depth) {
            texsurf = &n->surf[k->texture_surface];
            bind = &texsurf->tex;
        }
        if (k->convert >= 0) log_once(&unsupported_seen, 4, "palette conversions of render targets (drawn untextured)");
    }
    sceGxmSetVertexProgram(dev.context, dev.draw_vp);
    sceGxmSetFragmentProgram(dev.context, fp);
    GXM_CHECK(sceGxmSetFragmentTexture(dev.context, 0, bind ? bind : &dev.blank));
    sceGxmSetFrontDepthFunc(dev.context, depth_on ? depth_funcs[depth_fn & 7] : SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(dev.context, depth_on && depth_write ? SCE_GXM_DEPTH_WRITE_ENABLED : SCE_GXM_DEPTH_WRITE_DISABLED);
    uint32_t T = t->scale ? t->scale : 1;
    int x0 = k->scissor[0] * (int)T, y0 = k->scissor[1] * (int)T, x1 = k->scissor[2] * (int)T, y1 = k->scissor[3] * (int)T;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)t->w) x1 = t->w;
    if (y1 > (int)t->h) y1 = t->h;
    if (x1 <= x0 || y1 <= y0) return;
    sceGxmSetRegionClip(dev.context, SCE_GXM_REGION_CLIP_OUTSIDE, x0, y0, x1 - 1, y1 - 1);
    draw_uniforms(k, t, texsurf, tex, out_mode, draw_param);
    uint32_t TT = t->scale ? t->scale : 1;
    draw_vertices(p->vertices, k->first, k->count, (float)t->w / TT, (float)t->h / TT,
                  k->constants.fog[3], k->constants.mesh_fog[3]);
}

/* render.rs's draw_passes on GXM: one pass, or RGB with the factor as A then alpha only. */
static void draw(DhdrNative *n, const DhdrPicture *p, const DhdrCommand *k, DhdrPictureResult *out) {
    if (k->target < 0 || k->target >= MAX_SURFACES || !k->count) return;
    if (k->constants.flags & 4096) { log_once(&unsupported_seen, 8, "translated VU1 mesh draws (Native VU stays off on the Vita)"); return; }
    uint32_t blend_key = k->blend_key, mask = k->color_mask;
    uint32_t src = blend_key >> 1 & 31, dst = blend_key >> 6 & 31, op = blend_key >> 11 & 7;
    if ((blend_key & 1) && src == 1 && dst == 2 && (op == 0 || op == 1 || op == 3)) { blend_key = 0; mask &= 8; }
    uint32_t dk = k->depth_key;
    int depth_on = k->depth >= 0 && (dk & 8) && n->surf[k->depth].data;
    int depth_write = (dk & 4) != 0;
    if (!mask && !(depth_on && depth_write)) return;
    if (!scene_begin(n, k->target, depth_on ? k->depth : -1)) return;
    int blends = blend_key & 1;
    int uses_as = blends && (src == 5 || src == 6 || dst == 5 || dst == 6);
    int uses_fix = blends && (src == 14 || src == 15 || dst == 14 || dst == 15);
    out->draws++;
    if (!uses_as && !uses_fix) {
        draw_pass(n, p, k, blend_key, mask, depth_on, dk & 3, depth_write, 0);
        return;
    }
    /* depth function: render.rs's key carries dk & 3 (0 never ... 4 equal through the write bit) */
    uint32_t fn = dk & 3;
    if (mask & 7) draw_pass(n, p, k, blend_key, mask & 7, depth_on, fn, depth_write, uses_as ? 1 : 2);
    if (!(mask & 8)) return;
    out->two_pass_draws++;
    /* the alpha: no write, EQUAL after a write */
    draw_pass(n, p, k, 0, 8, depth_on, depth_write ? 4 : fn, 0, 0);
}

/* ---------------- copies, imports, alpha uploads ---------------- */

typedef struct RectVertex { float x, y, u, v; } RectVertex;

/* A rectangle [x0, x1) x [y0, y1) of the open scene's w x h target. */
static void rect_draw(uint32_t w, uint32_t h, float x0, float y0, float x1, float y1) {
    RectVertex *r = ring_alloc(6 * sizeof(RectVertex));
    if (!r) return;
    float l = x0 / w * 2 - 1, rr = x1 / w * 2 - 1, t = 1 - y0 / h * 2, b = 1 - y1 / h * 2;
    RectVertex q[6] = { { l, t, 0, 0 }, { rr, t, 1, 0 }, { l, b, 0, 1 }, { rr, t, 1, 0 }, { rr, b, 1, 1 }, { l, b, 0, 1 } };
    memcpy(r, q, sizeof q);
    GXM_CHECK(sceGxmSetVertexStream(dev.context, 0, r));
    GXM_CHECK(sceGxmDraw(dev.context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, dev.indices, 6));
}

static void blit(DhdrNative *n, int target, const Surface *src, int x, int y, int w, int h, int sx, int sy) {
    Surface *t = &n->surf[target];
    if (!scene_begin(n, target, -1)) return;
    uint32_t T = t->scale;
    int x0 = x * T, y0 = y * T, x1 = (x + w) * T, y1 = (y + h) * T;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)t->w) x1 = t->w;
    if (y1 > (int)t->h) y1 = t->h;
    if (x1 <= x0 || y1 <= y0) return;
    sceGxmSetVertexProgram(dev.context, dev.rect_vp);
    sceGxmSetFragmentProgram(dev.context, dev.blit_fp);
    n->fp = NULL;
    GXM_CHECK(sceGxmSetFragmentTexture(dev.context, 0, &src->tex));
    sceGxmSetFrontDepthFunc(dev.context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(dev.context, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetRegionClip(dev.context, SCE_GXM_REGION_CLIP_OUTSIDE, x0, y0, x1 - 1, y1 - 1);
    void *fb = NULL;
    GXM_CHECK(sceGxmReserveFragmentDefaultUniformBuffer(dev.context, &fb));
    float map[4] = { (float)(sx - x), (float)(sy - y), (float)T, (float)src->scale };
    float dim[4] = { (float)src->w, (float)src->h, 1.0f / src->w, 1.0f / src->h };
    GXM_CHECK(sceGxmSetUniformDataF(fb, prm.blit_map, 0, 4, map));
    GXM_CHECK(sceGxmSetUniformDataF(fb, prm.blit_dim, 0, 4, dim));
    rect_draw(t->w, t->h, (float)x0, (float)y0, (float)x1, (float)y1);
}

static void copy(DhdrNative *n, const DhdrCommand *k, DhdrPictureResult *out) {
    if (k->target < 0 || k->target >= MAX_SURFACES || k->source < 0 || k->source >= MAX_SURFACES) return;
    Surface *s = &n->surf[k->source];
    if (!s->data || s->depth || !n->surf[k->target].data) return;
    if (k->source == k->target) {
        /* through the scratch surface: the GPU can't read the surface it draws */
        Surface *scratch = &n->surf[SCRATCH_SURFACE];
        if (!scratch->data || scratch->scale != s->scale || scratch->w < s->w || scratch->h < s->h)
            if (!surface_make(scratch, s->scale, s->w, s->h, 0)) return;
        blit(n, SCRATCH_SURFACE, s, k->sx, k->sy, k->w, k->h, k->sx, k->sy);
        scene_end(n);
        blit(n, k->target, scratch, k->x, k->y, k->w, k->h, k->sx, k->sy);
        out->self_copies++;
        out->self_copy_px += (uint64_t)k->w * k->h;
    } else {
        blit(n, k->target, s, k->x, k->y, k->w, k->h, k->sx, k->sy);
        out->copies++;
        out->copy_px += (uint64_t)k->w * k->h;
    }
}

/* Waits until the GPU has done everything submitted (for a CPU write to a surface). */
static void gpu_idle(DhdrNative *n) {
    scene_end(n);
    sceGxmFinish(dev.context);
}

static void import(DhdrNative *n, const DhdrCommand *k, DhdrPictureResult *out) {
    if (k->target < 0 || k->target >= MAX_SURFACES || !k->pixels) return;
    Surface *t = &n->surf[k->target];
    if (!t->data || t->depth) return;
    gpu_idle(n);
    uint32_t T = t->scale;
    for (int y = 0; y < k->h; y++)
        for (uint32_t sy = 0; sy < T; sy++) {
            int ty = (k->y + y) * (int)T + (int)sy;
            if (ty < 0 || ty >= (int)t->h) continue;
            uint32_t *row = (uint32_t *)t->data + (uint32_t)ty * t->stride;
            for (int x = 0; x < k->w; x++) {
                uint32_t c = k->pixels[y * k->w + x];
                for (uint32_t sx = 0; sx < T; sx++) {
                    int tx = (k->x + x) * (int)T + (int)sx;
                    if (tx >= 0 && tx < (int)t->w) row[tx] = c;
                }
            }
        }
    out->imports++;
    out->import_px += (uint64_t)k->w * k->h;
}

/* native_upload_alpha: a 64 x 32 page of alpha bits, R = the bits set, G = the bits cleared. */
static void alpha_upload(DhdrNative *n, const DhdrCommand *k) {
    if (k->target < 0 || k->target >= MAX_SURFACES || !k->pixels) return;
    Surface *t = &n->surf[k->target];
    if (!t->data || t->depth) return;
    gpu_idle(n);
    uint32_t T = t->scale;
    for (int y = 0; y < 32 * (int)T; y++) {
        int ty = k->y * (int)T + y;
        if (ty < 0 || ty >= (int)t->h) continue;
        uint8_t *row = (uint8_t *)t->data + (uint32_t)ty * t->stride * 4;
        for (int x = 0; x < 64 * (int)T; x++) {
            int tx = k->x * (int)T + x;
            if (tx < 0 || tx >= (int)t->w) continue;
            uint32_t u = k->pixels[(y / (int)T) * 64 + x / (int)T];
            uint8_t set = u & 255, clear = u >> 8 & 255;
            row[tx * 4 + 3] = (uint8_t)((row[tx * 4 + 3] & ~clear) | set);
        }
    }
}

/* ---------------- scanout and present ---------------- */

static int scan_out(DhdrNative *n, const DhdrPicture *p) {
    if (p->display_surface == -1) return n->shown;
    uint32_t w = p->display[5], h = p->display[6];   /* b.y, b.z */
    if (p->display_surface == -2 || p->display_surface < 0 || p->display_surface >= MAX_SURFACES || !w || !h ||
        w > 2048 || h > 2048) {
        /* the display is off: a black picture */
        if (n->screen.data) { gpu_idle(n); memset(n->screen.data, 0, n->screen.bytes); }
        n->shown = n->screen.data != NULL;
        return n->shown;
    }
    Surface *src = &n->surf[p->display_surface];
    if (!src->data || src->depth) return n->shown;
    if (!n->screen.data || n->screen.w < w || n->screen.h < h)
        if (!surface_make(&n->screen, 1, w, h, 0)) return 0;
    if (!scene_begin(n, -2, -1)) return 0;
    sceGxmSetVertexProgram(dev.context, dev.rect_vp);
    sceGxmSetFragmentProgram(dev.context, dev.scanout_fp);
    GXM_CHECK(sceGxmSetFragmentTexture(dev.context, 0, &src->tex));
    sceGxmSetFrontDepthFunc(dev.context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    sceGxmSetFrontDepthWriteEnable(dev.context, SCE_GXM_DEPTH_WRITE_DISABLED);
    sceGxmSetRegionClip(dev.context, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0, w - 1, h - 1);
    void *fb = NULL;
    GXM_CHECK(sceGxmReserveFragmentDefaultUniformBuffer(dev.context, &fb));
    uint32_t S = p->display[8] ? p->display[8] : 1;
    float display[4] = { (float)p->display[3], (float)p->display[4], (float)S, (float)(1u << (p->display[7] & 1)) };
    float dim[4] = { (float)src->w, (float)src->h, 1.0f / src->w, 1.0f / src->h };
    GXM_CHECK(sceGxmSetUniformDataF(fb, prm.scan_display, 0, 4, display));
    GXM_CHECK(sceGxmSetUniformDataF(fb, prm.scan_dim, 0, 4, dim));
    rect_draw(n->screen.w, n->screen.h, 0, 0, (float)w, (float)h);
    scene_end(n);
    n->display_w = w;
    n->display_h = h;
    n->shown = 1;
    return 1;
}

static int first_pictures = 2;   /* the first pictures log each step (a hang then names its step) */
#define TRACE(...) do { if (first_pictures > 0) gxm_log(__VA_ARGS__); } while (0)

int dhdr_native_picture(DhdrNative *n, const DhdrPicture *p, DhdrPictureResult *out) {
    if (!n || !p || !out || p->size != sizeof(DhdrPicture)) return 0;
    TRACE("trace: picture %u commands, %u vertices", (unsigned)p->command_count, (unsigned)p->vertex_count);
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&dev.gpu_lock);
    /* the ring slot this frame writes: the GPU must be done with its last use */
    ring.slot = (ring.slot + 1) % FRAMES;
    if (dev.submitted >= FRAMES) wait_frame(dev.submitted - FRAMES + 1);
    ring.used = 0;
    deferred_collect();
    if (p->movie_on && p->movie) log_once(&unsupported_seen, 16, "movies (the picture keeps the circuit's)");
    for (uint32_t i = 0; i < p->command_count; i++) {
        const DhdrCommand *k = &p->commands[i];
        TRACE("trace: command %u kind %u target %d", (unsigned)i, (unsigned)k->kind, (int)k->target);
        switch (k->kind) {
        case DHDR_CMD_DRAW: draw(n, p, k, out); break;
        case DHDR_CMD_COPY: copy(n, k, out); break;
        case DHDR_CMD_IMPORT: import(n, k, out); break;
        case DHDR_CMD_ALPHA_UPLOAD: alpha_upload(n, k); break;
        default: break;
        }
    }
    scene_end(n);
    TRACE("trace: commands done, scanout");
    out->shown = (uint32_t)scan_out(n, p);
    TRACE("trace: scanout done");
    out->display_width = n->display_w;
    out->display_height = n->display_h;
    pthread_mutex_unlock(&dev.gpu_lock);
    return 1;
}

/* The picture on the screen: the present draws it 4:3 in the middle (or stretched when r asks for
   the whole width) and ends the frame. */
static void present_frame(DhdrNative *n, int stretch) {
    unsigned back = dev.display_back;
    GXM_CHECK(sceGxmBeginScene(dev.context, 0, dev.display_target, NULL, NULL, dev.display_sync[back], &dev.display_surface[back], NULL));
    sceGxmSetCullMode(dev.context, SCE_GXM_CULL_NONE);
    sceGxmSetViewport(dev.context, DISPLAY_W * 0.5f, DISPLAY_W * 0.5f, DISPLAY_H * 0.5f, -(DISPLAY_H * 0.5f), 0.0f, 1.0f);
    sceGxmSetRegionClip(dev.context, SCE_GXM_REGION_CLIP_OUTSIDE, 0, 0, DISPLAY_W - 1, DISPLAY_H - 1);
    sceGxmSetVertexProgram(dev.context, dev.rect_vp);
    sceGxmSetFragmentProgram(dev.context, dev.present_fp);
    sceGxmSetFrontDepthFunc(dev.context, SCE_GXM_DEPTH_FUNC_ALWAYS);
    /* black around the picture: the screen buffers start zeroed and the picture always covers the
       same middle, so only the picture is drawn */
    if (n && n->shown && n->screen.data) {
        SceGxmTexture t = n->screen.tex;
        GXM_CHECK(sceGxmTextureSetMinFilter(&t, (n->flags & DHDR_NATIVE_POINT_FILTER) ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR));
        GXM_CHECK(sceGxmTextureSetMagFilter(&t, (n->flags & DHDR_NATIVE_POINT_FILTER) ? SCE_GXM_TEXTURE_FILTER_POINT : SCE_GXM_TEXTURE_FILTER_LINEAR));
        GXM_CHECK(sceGxmSetFragmentTexture(dev.context, 0, &t));
        float pw = stretch ? DISPLAY_W : DISPLAY_H * 4.0f / 3.0f, x0 = (DISPLAY_W - pw) * 0.5f;
        RectVertex *r = ring_alloc(6 * sizeof(RectVertex));
        if (r) {
            float u1 = (float)n->display_w / n->screen.w, v1 = (float)n->display_h / n->screen.h;
            float l = x0 / DISPLAY_W * 2 - 1, rr = (x0 + pw) / DISPLAY_W * 2 - 1;
            RectVertex q[6] = { { l, 1, 0, 0 }, { rr, 1, u1, 0 }, { l, -1, 0, v1 }, { rr, 1, u1, 0 }, { rr, -1, u1, v1 }, { l, -1, 0, v1 } };
            memcpy(r, q, sizeof q);
            GXM_CHECK(sceGxmSetVertexStream(dev.context, 0, r));
            GXM_CHECK(sceGxmDraw(dev.context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, dev.indices, 6));
        }
    }
    SceGxmNotification done = { dev.notify, ++dev.submitted };
    GXM_CHECK(sceGxmEndScene(dev.context, NULL, &done));
    GXM_CHECK(sceGxmPadHeartbeat(&dev.display_surface[back], dev.display_sync[back]));
    DisplayData dd = { dev.display_data[back] };
    GXM_CHECK(sceGxmDisplayQueueAddEntry(dev.display_sync[dev.display_front], dev.display_sync[back], &dd));
    dev.display_front = back;
    dev.display_back = (back + 1) % DISPLAY_BUFFERS;
}

int dhdr_native_present(DhdrNative *n, DhdrSurface *s, const DhdrPresentRect *r) {
    (void)s;
    if (!n) return -1;
    if (r && (!r->window_w || !r->window_h)) return 0;
    pthread_mutex_lock(&dev.gpu_lock);
    present_frame(n, r && r->cut[2] - r->cut[0] >= (int32_t)r->window_w && r->fill == 0 &&
                         (float)(r->rect[2] - r->rect[0]) > 1.9f);
    pthread_mutex_unlock(&dev.gpu_lock);
    return 1;
}

int dhdr_native_read_begin(DhdrNative *n, uint32_t *w, uint32_t *h) {
    if (!n || !n->shown) { *w = *h = 0; return 0; }
    *w = n->display_w;
    *h = n->display_h;
    return 1;
}
int dhdr_native_read_finish(DhdrNative *n, uint32_t *pixels) {
    if (!n || !n->shown) return 0;
    pthread_mutex_lock(&dev.gpu_lock);
    sceGxmFinish(dev.context);
    for (uint32_t y = 0; y < n->display_h; y++)
        memcpy(pixels + y * n->display_w, (uint32_t *)n->screen.data + y * n->screen.stride, n->display_w * 4);
    pthread_mutex_unlock(&dev.gpu_lock);
    return 1;
}

/* The Z probe (finding 097): the copy is the surface's memory once the frame it was asked in has
   finished, read without waiting. */
int dhdr_native_zread_start(DhdrNative *n, uint32_t index, const uint32_t rect[4], uint64_t tag) {
    if (!n || index >= MAX_SURFACES || !n->surf[index].depth || rect[2] > 64 || rect[3] > 64) return 0;
    n->zread_on = 1;
    n->zread_index = index;
    memcpy(n->zread_rect, rect, sizeof n->zread_rect);
    n->zread_tag = tag;
    n->zread_frame = dev.submitted + 1;
    return 1;
}
int dhdr_native_zread_take(DhdrNative *n, uint32_t *out, uint32_t cap, uint32_t rect_out[4], uint64_t *tag_out) {
    if (!n || !n->zread_on || !frame_done(n->zread_frame)) return 0;
    Surface *s = &n->surf[n->zread_index];
    uint32_t w = n->zread_rect[2], h = n->zread_rect[3], T = s->scale ? s->scale : 1;
    if (w * h > cap || !s->data) { n->zread_on = 0; return 0; }
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t px = (n->zread_rect[0] + x) * T + T / 2, py = (n->zread_rect[1] + y) * T + T / 2;
            out[y * w + x] = px < s->w && py < s->h ? ((uint32_t *)s->data)[py * s->stride + px] : 0;
        }
    memcpy(rect_out, n->zread_rect, sizeof n->zread_rect);
    *tag_out = n->zread_tag;
    n->zread_on = 0;
    return 1;
}

/* ---------------- what the Vita build leaves out ---------------- */

DhdrSurface *dhdr_surface_create(const DhdrWindow *w, uint32_t present_flags) {
    (void)w; (void)present_flags;
    /* The Vita has one screen, owned by this file: a non-NULL token lets the front end present. */
    return (DhdrSurface *)&dev;
}
void dhdr_surface_destroy(DhdrSurface *s) { (void)s; }
uint32_t dhdr_surface_usage(const DhdrSurface *s) { (void)s; return 0; }
void dhdr_surface_present(DhdrSurface *s) { (void)s; }
void dhdr_surface_counter(DhdrSurface *s, int enabled, int server_ms, int race_ms, int riders_ms, double seconds) {
    (void)s; (void)enabled; (void)server_ms; (void)race_ms; (void)riders_ms; (void)seconds;
}
void dhdr_surface_touch(DhdrSurface *s, const float *items, uint32_t count, float width_mm, float height_mm) {
    (void)s; (void)items; (void)count; (void)width_mm; (void)height_mm;
}
DhdrExact *dhdr_exact_create(uint32_t raster_flags) {
    (void)raster_flags;
    log_once(&unsupported_seen, 32, "the exact renderer (the Vita uses the native one)");
    return NULL;
}
void dhdr_exact_destroy(DhdrExact *x) { (void)x; }
int dhdr_present_exact(DhdrSurface *s, DhdrExact *x, const uint32_t *pixels, uint32_t w, uint32_t h,
                       uint32_t window_w, uint32_t window_h) {
    (void)s; (void)x; (void)pixels; (void)w; (void)h; (void)window_w; (void)window_h;
    return 0;
}

/* ---------------- used by the Vita's own start screen (vita_main.c) ---------------- */

void gxm_present_picture(DhdrNative *n) {
    pthread_mutex_lock(&dev.gpu_lock);
    TRACE("trace: present");
    present_frame(n, 0);
    TRACE("trace: present done");
    if (first_pictures > 0) first_pictures--;
    pthread_mutex_unlock(&dev.gpu_lock);
}

void gxm_memory_line(char *out, unsigned size) {
    snprintf(out, size, "GPU memory: CDRAM %u/%u KiB (peak %u), main %u/%u KiB (peak %u)",
             cdram.used >> 10, cdram.size >> 10, cdram.peak >> 10, mainmem.used >> 10, mainmem.size >> 10, mainmem.peak >> 10);
}

/* ---------------- dhd_render_ext.h ---------------- */

int dhdr_native_picture_indexed(DhdrNative *n, const DhdrPicture *p, const uint32_t *indices, uint32_t index_count,
                                DhdrPictureResult *out) {
    if (!indices) return dhdr_native_picture(n, p, out);
    /* Expanded on the CPU: the picture with its vertices in index order. */
    DhdrVertex *v = malloc((size_t)index_count * sizeof *v);
    if (!v) return 0;
    for (uint32_t i = 0; i < index_count; i++) v[i] = indices[i] < p->vertex_count ? p->vertices[indices[i]] : p->vertices[0];
    DhdrPicture q = *p;
    q.vertices = v;
    q.vertex_count = index_count;
    int r = dhdr_native_picture(n, &q, out);
    free(v);
    return r;
}
uint32_t dhdr_perf_read(uint64_t *out, uint32_t count) {
    uint64_t v[6] = { 2, 0, 0, 0, 3, 1 };   /* no GPU timer yet, fifo, integrated */
    uint32_t n = count < 6 ? count : 6;
    memcpy(out, v, n * sizeof *v);
    return n;
}
void dhdr_memory_report(const char *what, uint64_t asked) {
    char line[160];
    gxm_memory_line(line, sizeof line);
    gxm_log("memory: %s failed (%llu bytes); %s", what, (unsigned long long)asked, line);
}
int dhdr_native_meshes(void) { return 0; }
void dhdr_native_pipeline_list(const char *path) { (void)path; }
void dhdr_picture(float brightness, float contrast, float saturation, float gamma) {
    (void)brightness; (void)contrast; (void)saturation; (void)gamma;
}
const char *dhdr_native_pipeline_crash(uint64_t *key) { *key = 0; return NULL; }
static struct { uint32_t index, rect[4]; } surface_read;
int dhdr_native_surface_read_begin(DhdrNative *n, uint32_t index, const uint32_t rect[4], uint32_t size[2]) {
    if (!n || index >= MAX_SURFACES || !n->surf[index].data || n->surf[index].depth) return 0;
    Surface *s = &n->surf[index];
    uint32_t T = s->scale, gw = s->w / T, gh = s->h / T;
    uint32_t x = rect[0] < gw ? rect[0] : gw, y = rect[1] < gh ? rect[1] : gh;
    size[0] = rect[2] < gw - x ? rect[2] : gw - x;
    size[1] = rect[3] < gh - y ? rect[3] : gh - y;
    if (!size[0] || !size[1]) return 0;
    surface_read.index = index;
    surface_read.rect[0] = x; surface_read.rect[1] = y; surface_read.rect[2] = size[0]; surface_read.rect[3] = size[1];
    return 1;
}
int dhdr_native_surface_read_finish(DhdrNative *n, uint32_t *pixels) {
    Surface *s = &n->surf[surface_read.index];
    uint32_t T = s->scale;
    pthread_mutex_lock(&dev.gpu_lock);
    gpu_idle(n);
    pthread_mutex_unlock(&dev.gpu_lock);
    for (uint32_t y = 0; y < surface_read.rect[3]; y++)
        for (uint32_t x = 0; x < surface_read.rect[2]; x++) {
            uint32_t sum[4] = { 0, 0, 0, 0 };
            for (uint32_t j = 0; j < T; j++)
                for (uint32_t i = 0; i < T; i++) {
                    const uint8_t *c = (const uint8_t *)s->data +
                        (((surface_read.rect[1] + y) * T + j) * s->stride + (surface_read.rect[0] + x) * T + i) * 4;
                    for (int b = 0; b < 4; b++) sum[b] += c[b];
                }
            uint32_t d = T * T;
            pixels[y * surface_read.rect[2] + x] = (sum[0] / d) | (sum[1] / d) << 8 | (sum[2] / d) << 16 | (sum[3] / d) << 24;
        }
    return 1;
}
void dhdr_startup_end(int code) { (void)code; }

/* vitaShaRK switches libshacccg's extensions on and off around each compile through the
   SceShaccCgExt library (taiHEN). These shaders are plain Cg and need none of them, so the two calls
   do nothing here and taiHEN is not linked. */
void sceShaccCgExtEnableExtensions(void) {}
void sceShaccCgExtDisableExtensions(void) {}

/* The screen buffer the last present drew into, for a picture of the screen (vita_main.c). */
const uint32_t *gxm_debug_screen(unsigned *stride) {
    pthread_mutex_lock(&dev.gpu_lock);
    sceGxmFinish(dev.context);
    pthread_mutex_unlock(&dev.gpu_lock);
    *stride = DISPLAY_STRIDE;
    return dev.display_data[dev.display_front];
}
