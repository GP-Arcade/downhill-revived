/* Guest linear memory on the PS Vita: the page table of vita_guest.h over a few memory blocks.
   Replaces port/host64/guest_memory.c and its OS backends in the Vita build; the policy is the
   same (RAM and its views always there, the module's own memory committed at instantiation,
   everything else committed by its owner on demand, an access to anything uncommitted faults),
   the mechanism is the Vita's:

   - RAM: one 32 MiB block. Its canonical place (0x08000000) and the five views the other hosts
     map with the OS (0x00400000, 0x20400000, 0x28000000, 0x30400000, 0x38000000, the low ones
     starting 4 MiB into RAM) are table entries pointing at it.
   - low: [0, 4 MiB), the module's shadow stack below the low view (wasm-ld --stack-first).
   - high: [0x70000000, end), the scratchpad, the HLE window and the module's own data and heap,
     one block sized at instantiation with room to grow (VITA_HIGH_MIB, default 48 MiB).
   - everything else the module or the host commits (EE stack slots, the bridge arena, the
     hardware windows) gets a block when first committed, whole 1 MiB pages at a time. The bridge
     arena is committed whole on its first use, so its allocations never straddle two blocks.

   A Vita app can't protect pages, so there are no guard pages inside a block: an EE stack that
   overflows runs into the slot below instead of faulting. Written for this port. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/sysmem.h>
#include "wasm-rt.h"
#include "core_host.h"
#include "memory_layout.h"
#include "vita_guest.h"

#ifndef VITA_HIGH_MIB
#define VITA_HIGH_MIB 48u
#endif
#define PAGE (1u << VITA_PAGE_SHIFT)
#define RAM_SIZE 0x02000000u
#define LOW_SIZE 0x00400000u
#define BRIDGE_LO 0x07000000u
#define BRIDGE_HI 0x07800000u

uintptr_t guest_base;   /* core_host.h's: unused here (no single base), 0 */
uint32_t vita_page_delta[VITA_PAGES];
static wasm_rt_memory_t *owner;

typedef struct { uint32_t guest, size; uint8_t *host; SceUID uid; } Block;
enum { MAX_BLOCKS = 96 };
static Block blocks[MAX_BLOCKS];
static unsigned nblocks;
static uint8_t *ram;
static uint32_t high_end;   /* the high block's end: the memory can grow up to it */
static uint32_t warned;

static void fail(const char *what) {
    fprintf(stderr, "vita memory: %s\n", what);
    fflush(stderr);
    abort();
}
static uint32_t unmapped(unsigned page) { return 0u - (page << VITA_PAGE_SHIFT); }
static int page_mapped(unsigned page) { return vita_page_delta[page] != unmapped(page); }

static uint8_t *alloc_block(uint32_t guest, uint32_t size, const char *name) {
    if (nblocks == MAX_BLOCKS) fail("too many blocks");
    uint32_t bytes = (size + 0xfffu) & ~0xfffu;
    SceUID uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, bytes, NULL);
    if (uid < 0) {
        fprintf(stderr, "vita memory: no %u KiB block for guest 0x%08x (%s): 0x%08x\n",
                (unsigned)(bytes >> 10), (unsigned)guest, name, (unsigned)uid);
        return NULL;
    }
    void *base = NULL;
    sceKernelGetMemBlockBase(uid, &base);
    memset(base, 0, bytes);
    blocks[nblocks++] = (Block){guest, bytes, base, uid};
    return base;
}
/* Points the pages of guest [guest, guest + size) at host. */
static void map_pages(uint32_t guest, uint32_t size, const uint8_t *host) {
    for (uint32_t at = guest; at - guest < size; at += PAGE)
        vita_page_delta[at >> VITA_PAGE_SHIFT] = (uint32_t)(uintptr_t)host - guest;
}

uint32_t vita_guest_address(const void *p) {
    uintptr_t h = (uintptr_t)p;
    if (ram && h - (uintptr_t)ram < RAM_SIZE) return 0x08000000u + (uint32_t)(h - (uintptr_t)ram);
    for (unsigned i = 0; i < nblocks; i++)
        if (h - (uintptr_t)blocks[i].host < blocks[i].size)
            return blocks[i].guest + (uint32_t)(h - (uintptr_t)blocks[i].host);
    return 0;
}
int vita_span_contiguous(uint32_t address, uint32_t size) {
    if (size <= 1) return 1;
    uint32_t first = address >> VITA_PAGE_SHIFT, last = (address + size - 1) >> VITA_PAGE_SHIFT;
    if (last < first) return 0;  /* wraps past 4 GiB */
    uint32_t delta = vita_page_delta[first];
    for (uint32_t p = first + 1; p <= last; p++) {
        /* consecutive pages are contiguous when their host pages are: a view and canonical RAM
           share deltas only within the same view, so compare host addresses */
        uint32_t prev = ((p - 1) << VITA_PAGE_SHIFT) + vita_page_delta[p - 1];
        uint32_t cur = (p << VITA_PAGE_SHIFT) + vita_page_delta[p];
        if (cur != prev + PAGE) return 0;
    }
    (void)delta;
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

/* Commits [lo, hi): pages nothing backs yet get blocks, one per run of consecutive unbacked pages. */
static int commit_pages(uint32_t lo, uint32_t hi, const char *name) {
    uint32_t first = lo >> VITA_PAGE_SHIFT, last = (hi - 1) >> VITA_PAGE_SHIFT;
    for (uint32_t p = first; p <= last;) {
        if (page_mapped(p)) { p++; continue; }
        uint32_t q = p;
        while (q + 1 <= last && !page_mapped(q + 1)) q++;
        uint32_t guest = p << VITA_PAGE_SHIFT, size = (q - p + 1) << VITA_PAGE_SHIFT;
        uint8_t *host = alloc_block(guest, size, name);
        if (!host) return 0;
        map_pages(guest, size, host);
        if ((p > first || q < last) && warned < 8) {
            warned++;
            fprintf(stderr, "vita memory: commit [0x%08x, 0x%08x) joins an earlier block at a page edge "
                    "(an access across that edge would not be contiguous)\n", (unsigned)lo, (unsigned)hi);
        }
        p = q + 1;
    }
    return 1;
}

int host64_memory_reserved(uint64_t at, uint64_t size) {
    return owner && at + size <= owner->size && at + size >= at;
}
int host64_memory_commit(uint64_t at, uint64_t size) {
    if (!owner || at + size > owner->size || at + size < at) return 0;
    if (!size) return 1;
    uint32_t lo = (uint32_t)at, hi = (uint32_t)(at + size);
    if (lo >= HOST64_HIGH_BASE) return hi <= high_end;   /* inside the high block */
    if (hi <= LOW_SIZE) return 1;                        /* inside the low block */
    if (lo < BRIDGE_HI && hi > BRIDGE_LO) {              /* the bridge arena: whole, once */
        if (lo < BRIDGE_LO || hi > BRIDGE_HI) return 0;
        return commit_pages(BRIDGE_LO, BRIDGE_HI, "dhd bridge");
    }
    return commit_pages(lo, hi, "dhd guest");
}
int host64_memory_commit_stack(uint32_t sp) {
    if (sp > HOST64_MODULE_BASE) return 1;
    return sp > HOST64_NULL_GUARD && sp <= LOW_SIZE;
}
int host64_memory_guest(uintptr_t host, uint64_t *at) {
    uint32_t g = vita_guest_address((const void *)host);
    if (!g) return 0;
    *at = g;
    return 1;
}
int host64_memory_owns(uintptr_t host) { uint64_t at; return host64_memory_guest(host, &at); }
void host64_memory_wild(uint64_t address) {
    fprintf(stderr, "vita memory: access outside the guest's memory at 0x%llx\n", (unsigned long long)address);
    fflush(stderr);
    abort();
}

void wasm_rt_allocate_memory(wasm_rt_memory_t *m, uint64_t initial, uint64_t max, bool is64, uint32_t page_size) {
    if (owner || is64 || page_size != 65536 || initial < HOST64_MIN_MEMORY_SIZE / 65536 ||
        initial > max || max > 65536u || initial * 65536 <= HOST64_MODULE_BASE)
        fail("unsupported module memory layout");
    for (unsigned p = 0; p < VITA_PAGES; p++) vita_page_delta[p] = unmapped(p);
    ram = alloc_block(0x08000000u, RAM_SIZE, "dhd ram");
    uint8_t *low = alloc_block(0, LOW_SIZE, "dhd low");
    uint64_t end = initial * 65536 + 0x10000;  /* the 64 KiB window above, as on the other hosts */
    uint64_t want = (uint64_t)HOST64_HIGH_BASE + ((uint64_t)VITA_HIGH_MIB << 20);
    if (want < end) want = end;
    want = (want + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    uint8_t *high = alloc_block(HOST64_HIGH_BASE, (uint32_t)(want - HOST64_HIGH_BASE), "dhd high");
    if (!ram || !low || !high) fail("guest memory blocks");
    high_end = (uint32_t)want;
    map_pages(0x08000000u, RAM_SIZE, ram);
    /* the full views and the low views (4 MiB into RAM, 28 MiB long) */
    map_pages(0x28000000u, RAM_SIZE, ram);
    map_pages(0x38000000u, RAM_SIZE, ram);
    map_pages(0x00400000u, RAM_SIZE - LOW_SIZE, ram + LOW_SIZE);
    map_pages(0x20400000u, RAM_SIZE - LOW_SIZE, ram + LOW_SIZE);
    map_pages(0x30400000u, RAM_SIZE - LOW_SIZE, ram + LOW_SIZE);
    map_pages(0, LOW_SIZE, low);
    map_pages(HOST64_HIGH_BASE, high_end - HOST64_HIGH_BASE, high);
    fprintf(stderr, "vita memory: RAM 32 MiB, low 4 MiB, high %u MiB (the module's memory starts at %u MiB "
            "of it, room to grow to %u MiB)\n", (unsigned)((high_end - HOST64_HIGH_BASE) >> 20),
            (unsigned)((initial * 65536 - HOST64_HIGH_BASE) >> 20), (unsigned)((high_end - 0x10000 - HOST64_HIGH_BASE) >> 20));
    /* data: wasm2c reads it once per function as the memory's base; this adapter ignores it, but
       it stays a valid pointer (the high block) for anything that tests it */
    m->data = high; m->size = initial * 65536; m->data_end = high + (high_end - HOST64_HIGH_BASE);
    m->pages = initial; m->max_pages = max; m->is64 = false; m->page_size = page_size; owner = m;
}
uint64_t wasm_rt_grow_memory(wasm_rt_memory_t *m, uint64_t pages) {
    if (m != owner || pages > m->max_pages - m->pages) return UINT32_MAX;
    uint64_t old = m->pages, end = (old + pages) * 65536;
    if (end + 0x10000 > high_end) return UINT32_MAX;
    m->pages += pages; m->size = end;
    return old;
}
void wasm_rt_free_memory(wasm_rt_memory_t *m) {
    if (m != owner) fail("free of non-owner");
    for (unsigned i = 0; i < nblocks; i++) sceKernelFreeMemBlock(blocks[i].uid);
    nblocks = 0; ram = NULL; owner = NULL; high_end = 0;
    for (unsigned p = 0; p < VITA_PAGES; p++) vita_page_delta[p] = unmapped(p);
    m->data = m->data_end = NULL; m->size = m->pages = 0;
}
