/* The PS Vita's adapter for wasm2c's memory accesses: the same names as
   port/host64/memory_access.h, which prepare_wasm2c.py writes into the module's C, so the module's C
   is prepared the same way for every target. The Vita build puts port/vita first on the include
   path, so "memory_access.h" is this file there.

   Every access goes through the page table of vita_guest.h: host = guest + delta[guest >> 20]. The
   split sites' hot arm (base + address) can't be used here, so host64_base_ok is always 0 and the
   compiler keeps only the cold arm, which translates. Guest addresses are taken as 32 bits: wasm2c
   adds a memarg offset in 64 bits, and a sum past 4 GiB (a trap on the other hosts) wraps here and
   lands on a page that nothing backs, which faults all the same. */
#ifndef DHD_HOST64_MEMORY_ACCESS_H
#define DHD_HOST64_MEMORY_ACCESS_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "wasm-rt.h"
#include "memory_layout.h"
#include "vita_guest.h"
#if WASM_RT_USE_SEGUE || WABT_BIG_ENDIAN
#error The Vita adapter requires little-endian linear memory and Segue disabled
#endif

static inline uint64_t host64_memory_size(uint64_t size) { return size; }

#define HOST64_HOST(base, address) ((uint8_t *)vita_guest_pointer((uint32_t)(address)))
#define HOST64_SITE_BASE(lo, hi, b, off) (lo)
#define HOST64_HIGH_LOCAL(lo) (lo)

/* A span of any size whose pages may come from different blocks: whether all of [address,
   address + size) is one contiguous host range (guest_memory_vita.c). */
int vita_span_contiguous(uint32_t address, uint32_t size);

static inline __attribute__((always_inline)) uint8_t *
host64_memory_address(uint8_t *base, uint64_t address, uint64_t size) {
    (void)base; (void)size;
    return HOST64_HOST(base, address);
}
static inline __attribute__((always_inline)) uint8_t *
host64_memory_address_full(uint8_t *base, uint64_t address, uint64_t size) {
    return host64_memory_address(base, address, size);
}
static inline __attribute__((always_inline)) uint8_t *
host64_access_address(uint8_t *base, uint64_t address, uint64_t size) {
    return host64_memory_address(base, address, size);
}
static inline __attribute__((always_inline)) int host64_base_ok(uint32_t base, uint64_t offset) {
    (void)base; (void)offset;
    return 0;
}
static inline __attribute__((always_inline)) uint8_t *
host64_cold_address(uint8_t *base, uint64_t address, uint64_t size) {
    return host64_memory_address(base, address, size);
}
/* memory.copy: a span inside one block is a memmove; a span that crosses blocks (rare: a copy
   from one region's edge into the next) goes page by page through a snapshot, with the source's
   bytes read before any is written, as wasm's memory.copy promises. */
void vita_memory_copy_slow(uint32_t d, uint32_t s, uint32_t n);
static inline void host64_memory_copy(uint8_t *dest, uint64_t d, const uint8_t *src, uint64_t s,
                                      uint64_t n) {
    (void)dest; (void)src;
    if (__builtin_expect(vita_span_contiguous((uint32_t)d, (uint32_t)n) &&
                         vita_span_contiguous((uint32_t)s, (uint32_t)n), 1))
        memmove(vita_guest_pointer((uint32_t)d), vita_guest_pointer((uint32_t)s), (size_t)n);
    else
        vita_memory_copy_slow((uint32_t)d, (uint32_t)s, (uint32_t)n);
}
#endif
