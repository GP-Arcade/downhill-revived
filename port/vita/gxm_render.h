/* The Vita renderer's own entry points beside dhd_render.h (port/vita/gxm_render.c).
   GPL-3.0-or-later. */
#ifndef PORT_VITA_GXM_RENDER_H
#define PORT_VITA_GXM_RENDER_H
#include "dhd_render.h"

/* Where the Vita build keeps its files: the log, the shader cache, settings and the disc image. */
#define GXM_DATA "ux0:data/downhill"

void gxm_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Presents the native renderer's last picture (the start screen's own loop; the game goes through
   dhdr_native_present). */
void gxm_present_picture(DhdrNative *n);
/* One line about the GPU pools, for the log and the start screen. */
void gxm_memory_line(char *out, unsigned size);
uint32_t dhdr_device_max_texture(void);
const uint32_t *gxm_debug_screen(unsigned *stride);
int dhdr_device_lost(void);
#endif
