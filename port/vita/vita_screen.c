/* The Vita's answers to the fixed-surface calls of port/gs/present.c (named for iOS, whose path the
   Vita shares there): one 960 x 544 screen that never changes, owned by the renderer
   (gxm_render.c), and an app that is always in front (the Vita suspends a whole app it leaves,
   threads and all, so the game never sees itself in the background). Written for the Vita port. */
#include <stdbool.h>
#include <stdint.h>

void *ios_metal_get_layer(void) { return (void *)(uintptr_t)1; }   /* a token: the screen exists */
void ios_metal_get_drawable_size(int *out_w, int *out_h) { *out_w = 960; *out_h = 544; }
int ios_metal_consume_resized(void) { return 0; }
int ios_metal_consume_layer_changed(void) { return 0; }
double ios_metal_display_hz(void) { return 59.94; }
bool ios_game_is_active(void) { return true; }
void ios_text_input(int on) { (void)on; }   /* no text entry on the Vita yet (the online room name) */
