/* VitaSDK has no <sys/mman.h>. WABT's wasm-rt-impl.c includes it on every non-Windows host but
   uses nothing from it with WASM_RT_USE_MMAP=0 (the Vita's guest memory is guest_memory_vita.c). */
#ifndef DHD_VITA_COMPAT_SYS_MMAN_H
#define DHD_VITA_COMPAT_SYS_MMAN_H
#endif
