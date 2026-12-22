/* The Vita game app's start: the counterpart of port/host64/launcher.c. The game's core is not in
   the app (vita_core_abi.h): it is ux0:data/downhill/core.suprx, built from the player's own disc
   by port/vita/build_vita_core.py. Without it the app shows the start screen (vita_main.c) with a
   line that says so; with it, the core is loaded, bound and run as launcher.c runs the 64-bit
   builds' module: instantiated on the game thread, its memory and stack pointer given to the
   bridge and the fibers, then its main. Written for the Vita port. */
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exports_gen.h"   /* the import glue's view of the module (generated from host_api.h) */
#include "bridge.h"
#include "core_host.h"
#include "memory_layout.h"
#include "vita_core.h"
#include "../host/host_end.h"

#define CORE_PATH "ux0:data/downhill/core.suprx"

int _newlib_heap_size_user = 160 * 1024 * 1024;   /* the host's heap: the guest's memory is blocks of its own */
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

int vita_start_screen(const char *note);                 /* vita_main.c */
void vita_text_screen(const char *lines[], int count);   /* vita_main.c */
extern const VitaSymbol vita_imports[];                   /* imports_table.c (generated) */
extern const unsigned vita_nimports;

/* The callbacks' type check in imports_gen.c asks the module for a function type. The module's own
   call is variadic, so it is forwarded here for the shapes the import glue uses (up to 3 types). */
static wasm_rt_func_type_t (*core_func_type)(uint32_t, uint32_t, ...);
wasm_rt_func_type_t wasm2c_core_get_func_type(uint32_t params, uint32_t results, ...) {
    wasm_rt_type_t t[4] = {0};
    va_list va;
    va_start(va, results);
    for (uint32_t i = 0; i < params + results && i < 4; i++) t[i] = va_arg(va, wasm_rt_type_t);
    va_end(va);
    switch (params + results) {
    case 0: return core_func_type(params, results);
    case 1: return core_func_type(params, results, t[0]);
    case 2: return core_func_type(params, results, t[0], t[1]);
    case 3: return core_func_type(params, results, t[0], t[1], t[2]);
    default: return core_func_type(params, results, t[0], t[1], t[2], t[3]);
    }
}

static int core_missing(void) {
    SceIoStat st;
    return sceIoGetstat(CORE_PATH, &st) < 0;
}

static int game(void *unused) {
    (void)unused;
    struct w2c_env env;
    memset(&env, 0, sizeof env);
    void (*rt_init)(void) = vita_core_export("wasm_rt_init");
    void (*rt_free)(void) = vita_core_export("wasm_rt_free");
    void (*instantiate)(void *, struct w2c_env *) = vita_core_export("wasm2c_core_instantiate");
    void (*core_free)(void *) = vita_core_export("wasm2c_core_free");
    *(void **)&core_func_type = vita_core_export("wasm2c_core_get_func_type");
    /* the exports the host uses, by their wasm names (exports_gen.h's struct) */
    *(void **)&env.exports.w2c_core_memory = vita_core_export("memory");
    *(void **)&env.exports.w2c_core_0x5F_stack_pointer = vita_core_export("__stack_pointer");
    *(void **)&env.exports.w2c_core_0x5F_indirect_function_table = vita_core_export("__indirect_function_table");
    *(void **)&env.exports.w2c_core_port_disc_validate = vita_core_export("port_disc_validate");
    *(void **)&env.exports.w2c_core_0x5F_main_argc_argv = vita_core_export("__main_argc_argv");
    if (!env.exports.w2c_core_0x5F_main_argc_argv)
        *(void **)&env.exports.w2c_core_0x5F_main_argc_argv = vita_core_export("main");
    if (!rt_init || !instantiate || !core_free || !env.exports.w2c_core_memory || !env.exports.w2c_core_0x5F_stack_pointer ||
        !env.exports.w2c_core_0x5F_main_argc_argv) {
        fprintf(stderr, "vita: the core module lacks an export the app needs\n");
        return 3;
    }
    env.core = vita_core_instance();
    rt_init();
    instantiate(env.core, &env);
    host64_bridge_bind(env.exports.w2c_core_memory(env.core));
    uint32_t *sp = env.exports.w2c_core_0x5F_stack_pointer(env.core);
    host64_fiber_bind(sp);
    if (!host64_memory_commit_stack(*sp)) {
        fprintf(stderr, "vita: module shadow stack at 0x%08x is neither below the low RAM view nor above 0x%llx\n",
                *sp, HOST64_MODULE_BASE);
        return 3;
    }
    extern int hle_verbose;
    hle_verbose = getenv("DHD_LOG") != NULL;
    int code = host64_module_main(&env);
    if (host_fiber_current()) host64_fiber_shutdown();
    core_free(env.core);
    if (rt_free) rt_free();
    printf("vita: module exit: %d\n", code);
    return code;
}

int sdl_host_main(int (*game)(void *), void *arg);  /* port/host/sdl_host.c */

int main(void) {
    sceIoMkdir("ux0:data/downhill", 0777);
    if (core_missing()) return vita_start_screen("GAME CORE NOT FOUND: SEE DHD-VITA README");
    char error[320];
    if (!vita_core_load(CORE_PATH, vita_imports, vita_nimports, VITA_API_HASH, error, sizeof error)) {
        FILE *log = fopen("ux0:data/downhill/dhd.log", "w");
        if (log) { fprintf(log, "vita: %s\n", error); fclose(log); }
        const char *lines[] = { "DOWNHILL VITA PORT", "", "THE GAME CORE (CORE.SUPRX) DID NOT LOAD.",
                                "DETAILS: UX0:DATA/DOWNHILL/DHD.LOG", "", "PRESS START TO QUIT" };
        vita_text_screen(lines, (int)(sizeof lines / sizeof lines[0]));
        sceKernelExitProcess(0);
        return 0;
    }
    int code = sdl_host_main(game, NULL);
    host_end(code);
    return code;
}
