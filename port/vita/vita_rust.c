/* What the PC and phone builds take from the Rust static library (port/render), in C for the PS
   Vita, which has no Rust build of it yet:

   - dhd.ini (dhd_settings.h): read, saved and the install id, over the generated table of every
     setting (port/hle/settings_table.h, the same table the Rust crate keeps). The Vita's own
     defaults where the PC's can't apply: the native renderer at 1x, vsync on.
   - the controls (dhd_settings.h): every controller's default layout (the crate's PAD_DEFAULTS);
     rebinding from the settings page is refused for now with a message.
   - the disc's online check (dhd_disc.h), Discord (dhd_presence.h), online play (port/net/ws.h):
     not on the Vita; each says so and the game plays offline.
   - the exact renderer (dhd_render.h): the Vita draws with the native renderer only.
   - PNG decoding (texture packs and button icons): none yet, so both are off.

   Written for the Vita port. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/processmgr.h>
#include "dhd_settings.h"
#include "dhd_disc.h"
#include "dhd_presence.h"
#include "dhd_render.h"
#include "../hle/settings_table.h"
#include "../net/ws.h"

/* ---- dhd.ini ---- */

/* The Vita's defaults where the PC's builtin can't apply (key, value). */
static const char *const vita_defaults[][2] = {
    {"renderer", "native"}, {"scale", "1"}, {"vsync", "1"}, {"fps", "60"}, {"textures", "off"},
    {"aa", "off"}, {"af", "off"}, {"native_vu", "off"}, {"launcher", "0"}, {"discord", "off"},
};

static const char *vita_default(const char *key, const char *builtin) {
    for (size_t i = 0; i < sizeof vita_defaults / sizeof vita_defaults[0]; i++)
        if (!strcmp(vita_defaults[i][0], key)) return vita_defaults[i][1];
    return builtin;
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    if (e - s >= 2 && ((s[0] == '"' && e[-1] == '"') || (s[0] == '\'' && e[-1] == '\''))) { e[-1] = 0; s++; }
    return s;
}

/* One "key = value" line of an ini (comments '#' or ';' and sections '[...]' skipped): 1 with the
   two parts (the line is cut in place). */
static int ini_line(char *line, char **key, char **value) {
    char *s = trim(line);
    if (!*s || *s == '#' || *s == ';' || *s == '[') return 0;
    char *eq = strchr(s, '=');
    if (!eq) return 0;
    *eq = 0;
    *key = trim(s);
    *value = trim(eq + 1);
    return **key != 0;
}

static const SettingInfo *setting(const char *key) {
    for (size_t i = 0; i < sizeof setting_table / sizeof setting_table[0]; i++)
        if (!strcmp(setting_table[i].key, key)) return &setting_table[i];
    return NULL;
}

int dhd_settings_read(const char *path, const char *key, char *out, size_t size) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[512];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        char *k, *v;
        if (ini_line(line, &k, &v) && !strcmp(k, key)) { snprintf(out, size, "%s", v); found = 1; }
    }
    fclose(f);
    return found;
}

int dhd_settings_load(const char *path, DhdSettingsGet get, DhdSettingsSet set, DhdSettingsUnknown unknown) {
    enum { N = sizeof setting_table / sizeof setting_table[0] };
    static char values[N][128];
    char have[N] = {0};
    FILE *f = fopen(path, "r");
    char line[512];
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *k, *v;
            if (!ini_line(line, &k, &v)) continue;
            const SettingInfo *s = setting(k);
            if (!s) {
                if (!strcmp(k, "name")) {
                    if (!(get && get("DHD_NET_NAME"))) set("DHD_NET_NAME", v);
                } else if (unknown && strcmp(k, "install_id") && strncmp(k, "pad", 3) && strcmp(k, "keyboard")) {
                    unknown(k);
                }
                continue;
            }
            size_t i = (size_t)(s - setting_table);
            if (!have[i]) { snprintf(values[i], sizeof values[i], "%s", v); have[i] = 1; }
        }
        fclose(f);
    }
    char overrides[1024] = ",";
    for (size_t i = 0; i < N; i++) {
        const SettingInfo *s = &setting_table[i];
        if (!s->env[0]) continue;
        if (get && get(s->env)) {
            if (strlen(overrides) + strlen(s->env) + 2 < sizeof overrides) { strcat(overrides, s->env); strcat(overrides, ","); }
            continue;
        }
        set(s->env, have[i] ? values[i] : vita_default(s->key, s->builtin));
    }
    set("DHD_ENV_OVERRIDES", overrides);
    return f != NULL;
}

int dhd_settings_save(const char *path, const char *key, const char *value) {
    const char *mode = getenv("DHD_SETTINGS");
    if (mode && !strcmp(mode, "none")) return 0;
    char *text = NULL;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size > 0 && size < (1 << 20) && (text = malloc((size_t)size + 1))) {
            size_t n = fread(text, 1, (size_t)size, f);
            text[n] = 0;
        }
        fclose(f);
    }
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *o = fopen(tmp, "wb");
    if (!o) { free(text); return 0; }
    if (!text) fputs("# Downhill Domination on the PS Vita: settings (dhd.ini)\n", o);
    int written = 0;
    for (char *line = text; line && *line;) {
        char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) + 1 : strlen(line);
        char copy[512];
        size_t c = len < sizeof copy - 1 ? len : sizeof copy - 1;
        memcpy(copy, line, c);
        copy[c] = 0;
        char *k, *v;
        if (ini_line(copy, &k, &v) && !strcmp(k, key)) {
            if (!written) { fprintf(o, "%s = %s\n", key, value); written = 1; }
        } else {
            fwrite(line, 1, len, o);
            if (!end) fputc('\n', o);
        }
        line += len;
    }
    if (!written) fprintf(o, "%s = %s\n", key, value);
    fclose(o);
    free(text);
    remove(path);
    return rename(tmp, path) == 0;
}

int dhd_settings_install_id(const char *path, char *out, size_t size) {
    if (size < 33) return 0;
    if (dhd_settings_read(path, "install_id", out, size) && strlen(out) == 32) return 1;
    uint64_t seed = sceKernelGetProcessTimeWide() ^ (uint64_t)(uintptr_t)out;
    for (int i = 0; i < 32; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        out[i] = "0123456789abcdef"[(seed >> 59) & 15];
    }
    out[32] = 0;
    dhd_settings_save(path, "install_id", out);
    return 1;
}

/* ---- the controls: each controller's default layout (the crate's PAD_DEFAULTS, by target) ---- */
static const unsigned char pad_default[16] = {1, 2, 3, 4, 9, 10, 21, 22, 7, 8, 6, 5, 11, 12, 13, 14};

void dhd_controls_layouts(const char *const values[DHD_CONTROLS_DEVICES], DhdControlsLayout out[DHD_CONTROLS_DEVICES],
                          DhdSettingsUnknown problem) {
    memset(out, 0, sizeof(DhdControlsLayout) * DHD_CONTROLS_DEVICES);
    for (int d = 1; d < DHD_CONTROLS_DEVICES; d++) {
        for (int t = 0; t < 16; t++) out[d].input[t][0] = pad_default[t];
        if (values && values[d] && values[d][0] && problem)
            problem("controller bindings in dhd.ini aren't read on the Vita yet: the defaults are used");
    }
}

int dhd_controls_edit(const char *const values[DHD_CONTROLS_DEVICES], int device, int edit, int target, int slot, int input,
                      int kind, char *value, size_t value_size, char *message, size_t message_size) {
    (void)values; (void)device; (void)edit; (void)target; (void)slot; (void)input; (void)kind;
    if (value_size) value[0] = 0;
    snprintf(message, message_size, "REBINDING ISN'T ON THE VITA YET");
    return -1;
}

size_t dhd_settings_schema_json(char *out, size_t size) { if (size) out[0] = 0; return 0; }
size_t dhd_settings_values_json(const char *path, char *out, size_t size) { (void)path; if (size) out[0] = 0; return 0; }
void dhd_settings_rider_name(const char *typed, char *out, size_t size) { snprintf(out, size, "%s", typed ? typed : ""); }

/* ---- the disc's online check, Discord, online play: not on the Vita ---- */
int dhd_disc_check(const char *iso, const char *cache, uint8_t digest[32], char *note, size_t size,
                   const int *stop, uint32_t pause_us) {
    (void)iso; (void)cache; (void)stop; (void)pause_us;
    memset(digest, 0, 32);
    snprintf(note, size, "online play isn't on the Vita");
    return -1;
}
int dhd_presence_start(const char *setting, DhdPresenceLog log) { (void)setting; (void)log; return 0; }
void dhd_presence_set(int kind, const char *track, int place, int riders, const char *room, int members, int max_members) {
    (void)kind; (void)track; (void)place; (void)riders; (void)room; (void)members; (void)max_members;
}
void dhd_presence_stop(void) {}
WsConn *ws_start(const char *url, const WsHandler *h) { (void)url; (void)h; return NULL; }
void ws_send(WsConn *ws, int binary, const void *data, size_t n) { (void)ws; (void)binary; (void)data; (void)n; }
void ws_stop(WsConn *ws) { (void)ws; }
int ws_race_rtt_ms(WsConn *ws) { (void)ws; return -1; }
void ws_test_cut(int ms) { (void)ms; }
int http_get(const char *url, char *out, size_t cap) { (void)url; if (cap) out[0] = 0; return -1; }

/* ---- the exact renderer: the Vita has the native one only ---- */
void dhdr_exact_write(DhdrExact *x, uint32_t buffer, uint32_t offset, const void *data, uint32_t bytes) {
    (void)x; (void)buffer; (void)offset; (void)data; (void)bytes;
}
void dhdr_exact_copy(DhdrExact *x, uint32_t from, uint32_t from_offset, uint32_t to, uint32_t to_offset, uint32_t bytes) {
    (void)x; (void)from; (void)from_offset; (void)to; (void)to_offset; (void)bytes;
}
void dhdr_exact_batch(DhdrExact *x, uint32_t dynamic_offset, uint32_t groups_x, uint32_t groups_y) {
    (void)x; (void)dynamic_offset; (void)groups_x; (void)groups_y;
}
void dhdr_exact_record(DhdrExact *x, uint32_t pipeline, uint32_t x_word, uint32_t y_word) {
    (void)x; (void)pipeline; (void)x_word; (void)y_word;
}
void dhdr_exact_submit(DhdrExact *x) { (void)x; }
int dhdr_exact_read_begin(DhdrExact *x, uint32_t buffer, const uint32_t want[16]) { (void)x; (void)buffer; (void)want; return 0; }
int dhdr_exact_read_finish(DhdrExact *x, uint32_t buffer, const uint32_t want[16], void *image) {
    (void)x; (void)buffer; (void)want; (void)image; return 0;
}
int dhdr_exact_capture_begin(DhdrExact *x, uint32_t *w, uint32_t *h) { (void)x; *w = *h = 0; return 0; }
int dhdr_exact_capture_finish(DhdrExact *x, uint32_t *pixels) { (void)x; (void)pixels; return 0; }
void dhdr_exact_stats(const DhdrExact *x, DhdrExactStats *out) { (void)x; memset(out, 0, sizeof *out); }

/* ---- PNG: none yet (texture packs and button icons stay off) ---- */
int dhdr_png_size(const uint8_t *data, size_t size, uint32_t *w, uint32_t *h) { (void)data; (void)size; *w = *h = 0; return 0; }
int dhdr_png_decode(const uint8_t *data, size_t size, uint8_t *rgba, uint32_t w, uint32_t h, uint32_t opaque) {
    (void)data; (void)size; (void)rgba; (void)w; (void)h; (void)opaque; return 0;
}
