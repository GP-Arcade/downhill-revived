/* The boundary between the Vita app and the game core module (stage 2 of the Vita port).

   The game core (the wasm2c C of build/wasm/dhd_core.wasm) is built from the player's own disc on
   their PC, so the Vita app can't contain it. It is a module of its own, core.suprx in
   ux0:data/downhill/, built by port/vita/build_vita_core.py; the app (built anywhere, no game
   code) loads it at start with sceKernelLoadStartModule and passes a VitaCoreBind as module_start's
   argument. The module resolves its imports by name from the app's table, and answers with its
   instance, its exports by name and the two pieces of state the app shares with it: wasm2c's
   call-depth counter (saved and restored by the fibers) and the page table (vita_guest.h, written
   by the app's guest memory, read by every access in the module).

   Both sides check VITA_CORE_ABI and the hash of port/host/host_api.h they were built from, so a
   core built against another version of the host is refused with a message, never run. */
#ifndef DHD_VITA_CORE_ABI_H
#define DHD_VITA_CORE_ABI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "wasm-rt.h"

#define VITA_CORE_ABI 1

typedef struct { const char *name; void *fn; } VitaSymbol;

/* What the app gives the module. */
typedef struct VitaHostServices {
    const VitaSymbol *imports;   /* every import the app implements, by wasm import name */
    unsigned nimports;
    void *(*malloc)(size_t);
    void *(*calloc)(size_t, size_t);
    void *(*realloc)(void *, size_t);
    void (*free)(void *);
    void *(*memalign)(size_t, size_t);
    void (*allocate_memory)(wasm_rt_memory_t *, uint64_t initial, uint64_t max, bool is64, uint32_t page_size);
    uint64_t (*grow_memory)(wasm_rt_memory_t *, uint64_t pages);
    void (*free_memory)(wasm_rt_memory_t *);
    void (*trap)(wasm_rt_trap_t);          /* reports and ends the process; never returns */
} VitaHostServices;

typedef struct VitaCoreBind {
    /* the app fills these */
    uint32_t abi, api_hash;
    const VitaHostServices *host;
    /* the module fills these */
    int ok;
    char error[256];
    void *instance;                       /* the module's w2c_core */
    const VitaSymbol *exports;            /* wasm exports by name, and the runtime's entry points */
    unsigned nexports;
    uint32_t *call_stack_depth;           /* wasm_rt_call_stack_depth */
    uint32_t *page_delta;                 /* vita_guest.h's table (VITA_PAGES entries) */
    const char *built;                    /* what the module was built from (for the log) */
} VitaCoreBind;

#endif
