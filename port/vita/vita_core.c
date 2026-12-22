/* The app's side of the core module (vita_core_abi.h): loads core.suprx, gives it the app's imports
   and services, and binds what it answers: its instance, its exports by name, wasm2c's call-depth
   counter and the page table. Written for the Vita port. */
#include <psp2/kernel/modulemgr.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vita_core_abi.h"
#include "vita_core.h"

uint32_t *vita_call_stack_depth;   /* the core's wasm_rt_call_stack_depth (vita_app_core.h) */
extern uint32_t *vita_page_delta;  /* guest_memory_vita.c */
static VitaCoreBind bind;
static VitaHostServices services;
static SceUID module;

static void *aligned(size_t alignment, size_t size) { return memalign(alignment, size); }
static void trap(wasm_rt_trap_t code) {
    static const char *const names[] = {"none", "out of bounds", "integer overflow", "division by zero",
        "invalid conversion", "unreachable", "indirect call", "uncaught exception", "unaligned atomic",
        "call stack exhausted", "memory exhausted"};
    fprintf(stderr, "vita core: trap: %s (code %d)\n", (unsigned)code < sizeof names / sizeof names[0] ?
            names[code] : "unknown", (int)code);
    fflush(stderr);
    void vita_core_trapped(int code) __attribute__((weak));
    if (vita_core_trapped) vita_core_trapped((int)code);
    abort();
}

/* The app's own wasm-rt calls (the bridge, the fibers) trap through the same report. */
void wasm_rt_trap(wasm_rt_trap_t code) { trap(code); }

int vita_core_load(const char *path, const VitaSymbol *imports, unsigned nimports, uint32_t api_hash,
                   char *error, size_t size) {
    services = (VitaHostServices){
        .imports = imports, .nimports = nimports,
        .malloc = malloc, .calloc = calloc, .realloc = realloc, .free = free, .memalign = aligned,
        .allocate_memory = wasm_rt_allocate_memory, .grow_memory = wasm_rt_grow_memory,
        .free_memory = wasm_rt_free_memory, .trap = trap,
    };
    memset(&bind, 0, sizeof bind);
    bind.abi = VITA_CORE_ABI; bind.api_hash = api_hash; bind.host = &services;
    VitaCoreBind *arg = &bind;
    int status = 0;
    module = sceKernelLoadStartModule(path, sizeof arg, &arg, 0, NULL, &status);
    if (module < 0) {
        snprintf(error, size, "can't load %s (0x%08x)", path, (unsigned)module);
        return 0;
    }
    if (!bind.ok) {
        snprintf(error, size, "%s: %s", path, bind.error[0] ? bind.error : "the module didn't start");
        return 0;
    }
    vita_call_stack_depth = bind.call_stack_depth;
    vita_page_delta = bind.page_delta;
    return 1;
}
void *vita_core_export(const char *name) {
    for (unsigned i = 0; i < bind.nexports; i++)
        if (!strcmp(bind.exports[i].name, name)) return bind.exports[i].fn;
    return NULL;
}
void *vita_core_instance(void) { return bind.instance; }
const char *vita_core_built(void) { return bind.built ? bind.built : "?"; }
