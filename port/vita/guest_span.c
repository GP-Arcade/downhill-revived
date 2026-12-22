/* The page table's span helpers that wasm2c's code calls (memory_access.h): compiled into the core
   module (build_vita_core.py), next to the table they read. Written for the Vita port. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "wasm-rt.h"
#include "vita_guest.h"
#define PAGE (1u << VITA_PAGE_SHIFT)

int vita_span_contiguous(uint32_t address, uint32_t size) {
    if (size <= 1) return 1;
    uint32_t first = address >> VITA_PAGE_SHIFT, last = (address + size - 1) >> VITA_PAGE_SHIFT;
    if (last < first) return 0;  /* wraps past 4 GiB */
    for (uint32_t p = first + 1; p <= last; p++) {
        /* consecutive guest pages are contiguous when their host pages are consecutive too */
        uint32_t prev = ((p - 1) << VITA_PAGE_SHIFT) + vita_page_delta[p - 1];
        uint32_t cur = (p << VITA_PAGE_SHIFT) + vita_page_delta[p];
        if (cur != prev + PAGE) return 0;
    }
    return 1;
}
void vita_memory_copy_slow(uint32_t d, uint32_t s, uint32_t n) {
    uint8_t *tmp = malloc(n ? n : 1);
    if (!tmp) wasm_rt_trap(WASM_RT_TRAP_EXHAUSTION);
    for (uint32_t i = 0; i < n;) {
        uint32_t at = s + i, chunk = PAGE - (at & (PAGE - 1));
        if (chunk > n - i) chunk = n - i;
        memcpy(tmp + i, vita_guest_pointer(at), chunk);
        i += chunk;
    }
    for (uint32_t i = 0; i < n;) {
        uint32_t at = d + i, chunk = PAGE - (at & (PAGE - 1));
        if (chunk > n - i) chunk = n - i;
        memcpy(vita_guest_pointer(at), tmp + i, chunk);
        i += chunk;
    }
    free(tmp);
}

