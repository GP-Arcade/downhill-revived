/* The Vita build's start screen while the port is under way: it starts the SceGxm renderer
   (gxm_render.c) through the same dhd_render.h calls the game's front end makes, draws a test
   picture made here (shapes, a checkerboard, translucency, depth, a copy, an upload and text in a
   small font of its own), and checks the disc image in ux0:data/downhill/ with the port's own disc
   check (port/host/disc_check.c). No game code runs yet and nothing of the game is shown: the
   picture is this file's own.

   When the renderer can't start (no libshacccg.suprx, as in Vita3K), the same text is written
   straight into a screen buffer instead, so the start never ends on a black screen.

   GPL-3.0-or-later. */
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dhd_render.h"
#include "gxm_render.h"
#include "dhd_render_ext.h"
#include "../host/disc_check.h"

/* ---------------- a 5 x 7 font (this file's own), rows top to bottom, bit 4 = left ---------------- */

static const char font_chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:./-()%,'!?+=_";
static const uint8_t font_rows[][7] = {
    {0,0,0,0,0,0,0},                                   /* space */
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14}, {30,17,17,17,17,17,30},
    {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16}, {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17},
    {14,4,4,4,4,4,14}, {7,2,2,2,2,18,12}, {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17}, {17,25,21,19,17,17,17}, {14,17,17,17,17,17,14}, {30,17,17,30,16,16,16},
    {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17}, {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4},
    {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31}, {31,2,4,2,1,17,14},
    {2,6,10,18,31,2,2}, {31,16,30,1,1,17,14}, {6,8,16,30,17,17,14}, {31,1,2,4,8,8,8},
    {14,17,17,14,17,17,14}, {14,17,17,15,1,2,12},
    {0,12,12,0,12,12,0}, {0,0,0,0,0,12,12}, {1,1,2,4,8,16,16}, {0,0,0,31,0,0,0},
    {2,4,8,8,8,4,2}, {8,4,2,2,2,4,8}, {24,25,2,4,8,19,3}, {0,0,0,0,12,4,8},
    {4,4,8,0,0,0,0}, {4,4,4,4,4,0,4}, {14,17,1,2,4,0,4}, {0,4,4,31,4,4,0},
    {0,0,31,0,31,0,0}, {0,0,0,0,0,0,31},
};
#define FONT_COUNT (int)(sizeof font_chars - 1)
#define CELL_W 6
#define CELL_H 8
#define ATLAS_W (16 * CELL_W)
#define ATLAS_H (4 * CELL_H)

static int glyph_index(char c) {
    if (c >= 'a' && c <= 'z') c -= 32;
    const char *p = strchr(font_chars, c);
    return p && c ? (int)(p - font_chars) : 0;
}

/* ---------------- the disc image ---------------- */

static int disc_read(void *context, uint64_t offset, void *buffer, size_t n) {
    SceUID fd = *(SceUID *)context;
    if (sceIoLseek(fd, (SceOff)offset, SCE_SEEK_SET) != (SceOff)offset) return 0;
    return sceIoRead(fd, buffer, n) == (int)n;
}

static void disc_status(char *out, size_t size) {
    SceUID dir = sceIoDopen(GXM_DATA);
    if (dir < 0) { snprintf(out, size, "DISC: NO FOLDER UX0:DATA/DOWNHILL YET"); return; }
    SceIoDirent e;
    int found = 0;
    snprintf(out, size, "DISC: NO .ISO IN UX0:DATA/DOWNHILL");
    while (!found && sceIoDread(dir, &e) > 0) {
        size_t len = strlen(e.d_name);
        if (len < 5 || strcasecmp(e.d_name + len - 4, ".iso")) continue;
        found = 1;
        char path[320];
        snprintf(path, sizeof path, GXM_DATA "/%s", e.d_name);
        SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
        if (fd < 0) { snprintf(out, size, "DISC: %s CAN'T BE OPENED", e.d_name); break; }
        uint64_t file_size = (uint64_t)sceIoLseek(fd, 0, SCE_SEEK_END);
        char id[32] = "";
        uint64_t volume = 0;
        int kind = disc_check_image(disc_read, &fd, file_size, id, sizeof id, &volume);
        sceIoClose(fd);
        switch (kind) {
        case DISC_GAME: snprintf(out, size, "DISC: USA DISC IMAGE FOUND (SCUS-97177)"); break;
        case DISC_NOT_ISO: snprintf(out, size, "DISC: %s IS NOT A DISC IMAGE", e.d_name); break;
        case DISC_NO_CNF: snprintf(out, size, "DISC: NO SYSTEM.CNF IN %s", e.d_name); break;
        case DISC_OTHER: snprintf(out, size, "DISC: ANOTHER GAME (%s)", id[0] ? id : "NO BOOT FILE"); break;
        default: snprintf(out, size, "DISC: IMAGE IS CUT SHORT"); break;
        }
        gxm_log("disc: %s (%llu bytes): %s", e.d_name, (unsigned long long)file_size, out);
    }
    sceIoDclose(dir);
}

/* ---------------- the CPU fallback: text straight into a screen buffer ---------------- */

void vita_text_screen(const char *lines[], int count) {
    SceUID uid = sceKernelAllocMemBlock("fallback", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, (1024 * 544 * 4 + 0x3FFFF) & ~0x3FFFF, NULL);
    if (uid < 0) return;
    uint32_t *fb = NULL;
    sceKernelGetMemBlockBase(uid, (void **)&fb);
    for (int i = 0; i < 1024 * 544; i++) fb[i] = 0xFF301810;
    for (int l = 0; l < count; l++)
        for (int c = 0; lines[l][c]; c++) {
            const uint8_t *g = font_rows[glyph_index(lines[l][c])];
            for (int y = 0; y < 7 * 3; y++)
                for (int x = 0; x < 5 * 3; x++)
                    if (g[y / 3] >> (4 - x / 3) & 1)
                        fb[(40 + l * 30 + y) * 1024 + 30 + c * 18 + x] = 0xFFFFFFFF;
        }
    SceDisplayFrameBuf f = { sizeof f, fb, 1024, SCE_DISPLAY_PIXELFORMAT_A8B8G8R8, 960, 544 };
    sceDisplaySetFrameBuf(&f, SCE_DISPLAY_SETBUF_NEXTFRAME);
    SceCtrlData pad;
    for (;;) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.buttons & SCE_CTRL_START) break;
        sceDisplayWaitVblankStart();
    }
}

/* ---------------- the test picture ---------------- */

#define GS_W 640
#define GS_H 448
#define MAX_VERTS 12000
#define MAX_CMDS 64
static DhdrVertex verts[MAX_VERTS];
static DhdrCommand cmds[MAX_CMDS];
static uint32_t nverts, ncmds;

static uint32_t rgba(int r, int g, int b, int a) { return (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16 | (uint32_t)a << 24; }

static void vert(float x, float y, float z, float s, float t, uint32_t c) {
    if (nverts >= MAX_VERTS) return;
    DhdrVertex *v = &verts[nverts++];
    v->x = x; v->y = y; v->z = z; v->s = s; v->t = t; v->q = 1; v->fog = 1; v->rgba = c;
}
static void quad(float x0, float y0, float x1, float y1, float z, float s0, float t0, float s1, float t1, uint32_t c0, uint32_t c1) {
    vert(x0, y0, z, s0, t0, c0); vert(x1, y0, z, s1, t0, c0); vert(x0, y1, z, s0, t1, c1);
    vert(x1, y0, z, s1, t0, c0); vert(x1, y1, z, s1, t1, c1); vert(x0, y1, z, s0, t1, c1);
}

/* A draw command over the vertices added since `first`. */
static DhdrCommand *draw_cmd(uint32_t first, uint32_t flags, uint32_t blend_key, uint8_t depth_key, DhdrTexture *tex,
                             uint32_t tw, uint32_t th) {
    DhdrCommand *k = &cmds[ncmds++];
    memset(k, 0, sizeof *k);
    k->kind = DHDR_CMD_DRAW;
    k->target = 0;
    k->depth = 1;
    k->texture_surface = DHDR_NO_INDEX;
    k->convert = DHDR_NO_INDEX;
    k->source = DHDR_NO_INDEX;
    k->color_mask = 15;
    k->depth_key = depth_key;
    k->blend_key = blend_key;
    k->blend_fix = 0x80;
    k->scissor[2] = GS_W; k->scissor[3] = GS_H;
    k->constants.flags = flags;
    k->constants.alpha_scale = 255;
    k->constants.scale = 1 | 1 << 8 | 1 << 16;
    k->constants.tex_size[0] = tw; k->constants.tex_size[1] = th;
    k->constants.atst = 1;
    k->first = first;
    k->count = nverts - first;
    k->texture = tex;
    return k;
}

static void text(float x, float y, float size, const char *s, DhdrTexture *font, uint32_t colour) {
    uint32_t first = nverts;
    for (int i = 0; s[i]; i++) {
        int g = glyph_index(s[i]);
        float s0 = (float)(g % 16 * CELL_W) / ATLAS_W, t0 = (float)(g / 16 * CELL_H) / ATLAS_H;
        float s1 = s0 + (float)CELL_W / ATLAS_W, t1 = t0 + (float)CELL_H / ATLAS_H;
        float cx = x + i * CELL_W * size;
        quad(cx, y, cx + CELL_W * size, y + CELL_H * size, 0.9f, s0, t0, s1, t1, colour, colour);
    }
    /* textured (1), texture alpha (2), TFX 0 (modulate), alpha test (64): A > 0 passes, else discarded */
    DhdrCommand *k = draw_cmd(first, 1 | 2 | 64, 0, 0, font, ATLAS_W, ATLAS_H);
    k->constants.atst = 6;          /* GREATER: A > 0 passes; the rest is discarded (flag 128 off) */
    k->constants.aref = 0;
}

/* Writes the display picture and the screen as PPM files beside the log (frame 120), so a run's
   picture can be checked without a photo. */
static void save_ppm(const char *path, const uint32_t *px, unsigned w, unsigned h, unsigned stride) {
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    char head[32];
    int n = snprintf(head, sizeof head, "P6\n%u %u\n255\n", w, h);
    sceIoWrite(fd, head, n);
    uint8_t *row = malloc(w * 3);
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            uint32_t c = px[y * stride + x];
            row[x * 3] = c & 255; row[x * 3 + 1] = c >> 8 & 255; row[x * 3 + 2] = c >> 16 & 255;
        }
        sceIoWrite(fd, row, w * 3);
    }
    free(row);
    sceIoClose(fd);
}
static void save_pictures(DhdrNative *n) {
    uint32_t w = 0, h = 0;
    if (dhdr_native_read_begin(n, &w, &h) && w && h) {
        uint32_t *px = malloc(w * h * 4);
        if (px && dhdr_native_read_finish(n, px)) save_ppm(GXM_DATA "/test-picture.ppm", px, w, h, w);
        free(px);
    }
    /* surface 0 itself (what the draws made, before the scanout), for diagnosis */
    uint32_t rect[4] = { 0, 0, 640, 448 }, size[2];
    if (dhdr_native_surface_read_begin(n, 0, rect, size)) {
        uint32_t *px = malloc(size[0] * size[1] * 4);
        if (px && dhdr_native_surface_read_finish(n, px)) {
            save_ppm(GXM_DATA "/test-surface0.ppm", px, size[0], size[1], size[0]);
            gxm_log("start: surface 0 pixel (100,100) = %08X, (300,220) = %08X", (unsigned)px[100 * size[0] + 100], (unsigned)px[220 * size[0] + 300]);
        }
        free(px);
    }
    unsigned stride = 0;
    const uint32_t *screen = gxm_debug_screen(&stride);
    gxm_log("start: screen pixel (480,272) = %08X", (unsigned)screen[272 * stride + 480]);
    save_ppm(GXM_DATA "/test-screen.ppm", screen, 960, 544, stride);
    gxm_log("start: frame 120 saved as test-picture.ppm (%ux%u) and test-screen.ppm", w, h);
}

/* The start screen (renderer test, disc check): the whole app until the game's core is built
   (stage 1), and what the game's app shows while ux0:data/downhill/core.suprx is missing
   (launcher_vita.c passes the line that says so as note). */
int vita_start_screen(const char *note) {
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    gxm_log("Downhill Domination Vita port: start screen (renderer test)");
    if (note) gxm_log("start: %s", note);
    char disc[128];
    disc_status(disc, sizeof disc);

    DhdrDeviceDesc desc;
    memset(&desc, 0, sizeof desc);
    desc.size = sizeof desc;
    desc.abi = DHDR_ABI_VERSION;
    DhdrNative *n = NULL;
    if (dhdr_device_init(&desc)) n = dhdr_native_create(0);
    if (!n) {
        const char *lines[] = { "DOWNHILL VITA PORT: START SCREEN", "",
                                "THE GPU RENDERER DID NOT START.",
                                "LIBSHACCCG.SUPRX WAS NOT FOUND IN", "UR0:DATA OR UR0:DATA/EXTERNAL.",
                                "DETAILS: UX0:DATA/DOWNHILL/GXM.LOG", "", disc, "", "PRESS START TO QUIT" };
        gxm_log("start: renderer not started; text screen shown");
        vita_text_screen(lines, (int)(sizeof lines / sizeof lines[0]));
        sceKernelExitProcess(0);
        return 0;
    }
    uint32_t size[2];
    if (!dhdr_native_surface(n, 0, 1, GS_W, GS_H, 0, size) || !dhdr_native_surface(n, 1, 1, GS_W, GS_H, 1, size) ||
        !dhdr_native_surface(n, 2, 1, 128, 128, 0, size)) {
        gxm_log("start: surfaces could not be made");
        sceKernelExitProcess(0);
        return 0;
    }
    /* textures: a checkerboard and the font atlas */
    static uint32_t checker[64 * 64], atlas[ATLAS_W * ATLAS_H];
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++)
            checker[y * 64 + x] = ((x / 8 + y / 8) & 1) ? rgba(240, 240, 250, 255) : rgba(40, 90, 200, 255);
    for (int g = 0; g < FONT_COUNT; g++)
        for (int y = 0; y < 7; y++)
            for (int x = 0; x < 5; x++)
                if (font_rows[g][y] >> (4 - x) & 1)
                    atlas[(g / 16 * CELL_H + y) * ATLAS_W + g % 16 * CELL_W + x] = rgba(255, 255, 255, 255);
    DhdrTexture *tex_checker = dhdr_texture_create(checker, 64, 64);
    DhdrTexture *tex_font = dhdr_texture_create(atlas, ATLAS_W, ATLAS_H);
    char mem[160];
    gxm_memory_line(mem, sizeof mem);
    gxm_log("start: %s", mem);

    static uint32_t upload[16 * 16];
    for (int i = 0; i < 16 * 16; i++) upload[i] = (i / 16 + i % 16) & 1 ? rgba(255, 200, 0, 255) : rgba(200, 0, 60, 255);

    SceCtrlData pad;
    uint64_t tick0 = 0, tick;
    sceRtcGetCurrentTick((SceRtcTick *)&tick0);
    unsigned frame = 0, fps = 0, frames_in_second = 0;
    uint64_t picture_us = 0, present_us = 0;
    for (;;) {
        sceCtrlPeekBufferPositive(0, &pad, 1);
        if (pad.buttons & SCE_CTRL_START) break;
        float time = frame / 60.0f;
        nverts = ncmds = 0;

        /* the depth buffer cleared (Z 0, ALWAYS with write) with the background's gradient */
        uint32_t first = nverts;
        quad(0, 0, GS_W, GS_H, 0.0f, 0, 0, 0, 0, rgba(20, 30, 60, 128), rgba(90, 40, 30, 128));
        draw_cmd(first, 0, 0, 8 | 4 | 1, NULL, 0, 0);

        /* a turning checkerboard, bilinear (flag 32), depth GEQUAL with write at Z 0.5 */
        first = nverts;
        float cx = 200, cy = 220, r = 120, a = time * 0.7f;
        float px[4], py[4];
        for (int i = 0; i < 4; i++) { px[i] = cx + r * cosf(a + i * 1.5708f); py[i] = cy + r * sinf(a + i * 1.5708f); }
        uint32_t white = rgba(128, 128, 128, 128);
        vert(px[0], py[0], 0.5f, 0, 0, white); vert(px[1], py[1], 0.5f, 2, 0, white); vert(px[3], py[3], 0.5f, 0, 2, white);
        vert(px[1], py[1], 0.5f, 2, 0, white); vert(px[2], py[2], 0.5f, 2, 2, white); vert(px[3], py[3], 0.5f, 0, 2, white);
        draw_cmd(first, 1 | 32, 0, 8 | 4 | 2, tex_checker, 64, 64);

        /* a bar at Z 0.3 behind it (GEQUAL: hidden where the board is) */
        first = nverts;
        quad(60, 200, 600, 240, 0.3f, 0, 0, 0, 0, rgba(0, 200, 80, 128), rgba(0, 120, 60, 128));
        draw_cmd(first, 0, 0, 8 | 4 | 2, NULL, 0, 0);

        /* a scene change: a block drawn into surface 2 (the copy below shows it), then back to
           surface 0, whose picture so far must still be there */
        first = nverts;
        float pulse = 0.5f + 0.5f * sinf(time * 3);
        quad(24, 0, 64, 16, 0.0f, 0, 0, 0, 0, rgba(0, (int)(80 + 175 * pulse), 255, 128), rgba(0, 60, 120, 128));
        draw_cmd(first, 0, 0, 0, NULL, 0, 0)->target = 2;

        /* a translucent triangle: Cs * As + Cd * (1 - As), As 64 = half (two passes: RGB, then A) */
        first = nverts;
        float tx = 430 + 60 * sinf(time);
        uint32_t pink = rgba(255, 60, 160, 64);
        vert(tx, 120, 0.8f, 0, 0, pink); vert(tx + 150, 330, 0.8f, 0, 0, pink); vert(tx - 150, 330, 0.8f, 0, 0, pink);
        draw_cmd(first, 0, 1 | 5 << 1 | 6 << 6 | 1 << 11, 0, NULL, 0, 0);

        /* a fogged strip (flag 16, the fog factor in the vertex: 1 = no fog) */
        first = nverts;
        quad(380, 360, 620, 400, 0.8f, 0, 0, 0, 0, rgba(250, 250, 250, 128), rgba(250, 250, 250, 128));
        for (uint32_t i = first; i < nverts; i++) verts[i].fog = verts[i].x < 500 ? 1.0f : 0.0f;
        DhdrCommand *fk = draw_cmd(first, 16, 0, 0, NULL, 0, 0);
        fk->constants.fog[0] = 40; fk->constants.fog[1] = 120; fk->constants.fog[2] = 220;

        /* an upload once (IMPORT: CPU write), then a copy of the board's corner to the right (COPY) */
        if (frame == 1) {
            DhdrCommand *k = &cmds[ncmds++];
            memset(k, 0, sizeof *k);
            k->kind = DHDR_CMD_IMPORT;
            k->target = 2; k->depth = k->texture_surface = k->convert = k->source = DHDR_NO_INDEX;
            k->x = 0; k->y = 0; k->w = 16; k->h = 16;
            k->pixels = upload;
        }
        {
            DhdrCommand *k = &cmds[ncmds++];
            memset(k, 0, sizeof *k);
            k->kind = DHDR_CMD_COPY;
            k->target = 0; k->depth = k->texture_surface = k->convert = DHDR_NO_INDEX;
            k->source = 2; k->x = 556; k->y = 20; k->w = 64; k->h = 16; k->sx = 0; k->sy = 0;
        }

        /* text */
        char line[96];
        text(20, 20, 2, "DOWNHILL VITA PORT: RENDERER TEST", tex_font, rgba(128, 128, 128, 128));
        snprintf(line, sizeof line, "SCEGXM OK   FRAME %u   FPS %u", frame, fps);
        text(20, 44, 2, line, tex_font, rgba(128, 128, 90, 128));
        if (note) text(20, 356, 2, note, tex_font, rgba(128, 100, 70, 128));
        text(20, 380, 2, disc, tex_font, rgba(100, 128, 128, 128));
        text(20, 404, 2, "PRESS START TO QUIT", tex_font, rgba(128, 128, 128, 128));

        DhdrPicture p;
        memset(&p, 0, sizeof p);
        p.size = sizeof p;
        p.vertex_count = nverts;
        p.command_count = ncmds;
        p.display_surface = 0;
        p.display[3] = 0; p.display[4] = 0;      /* origin */
        p.display[5] = GS_W; p.display[6] = GS_H; /* size */
        p.display[7] = 0; p.display[8] = 1;      /* rows, scale */
        p.scale = 1;
        p.vertices = verts;
        p.commands = cmds;
        DhdrPictureResult result;
        uint64_t cpu0 = sceKernelGetProcessTimeWide();
        if (!dhdr_native_picture(n, &p, &result)) { gxm_log("start: picture failed"); break; }
        if (frame == 0)
            gxm_log("start: first picture: %llu draws, %llu two-pass, %llu copies, shown %u (%ux%u)",
                    (unsigned long long)result.draws, (unsigned long long)result.two_pass_draws,
                    (unsigned long long)result.copies, result.shown, result.display_width, result.display_height);
        uint64_t cpu1 = sceKernelGetProcessTimeWide();
        gxm_present_picture(n);
        uint64_t cpu2 = sceKernelGetProcessTimeWide();
        picture_us += cpu1 - cpu0;   /* recording the frame for the GPU (includes waits for old frames) */
        present_us += cpu2 - cpu1;   /* the present (waits for a free screen buffer at 60 Hz) */
        if (frame == 120) save_pictures(n);
        frame++;
        frames_in_second++;
        sceRtcGetCurrentTick((SceRtcTick *)&tick);
        if (tick - tick0 >= 1000000) {
            fps = frames_in_second;
            frames_in_second = 0;
            tick0 = tick;
            if (frame < 600 || frame % 1800 < 60)
                gxm_log("start: frame %u, %u fps; per frame: picture %.1f ms, present %.1f ms", frame, fps,
                        fps ? picture_us / 1000.0 / fps : 0.0, fps ? present_us / 1000.0 / fps : 0.0);
            picture_us = present_us = 0;
        }
    }
    gxm_memory_line(mem, sizeof mem);
    gxm_log("start: quit after %u frames; %s", frame, mem);
    dhdr_texture_release(tex_checker);
    dhdr_texture_release(tex_font);
    sceKernelExitProcess(0);
    return 0;
}

#ifndef DHD_VITA_GAME
int main(void) { return vita_start_screen(NULL); }
#endif
