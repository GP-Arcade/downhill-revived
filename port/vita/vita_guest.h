/* The guest's memory on the PS Vita (stage 2 of the Vita port).

   The 64-bit hosts reserve 8 GiB and map the PS2 RAM several times over (its mirrors), so a guest
   address becomes a host address by one addition (port/host64/guest_memory.c). A Vita app has a
   32-bit address space and cannot place or alias memory where it likes, so here a guest address
   goes through a table of 1 MiB pages instead: host = guest + vita_page_delta[guest >> 20], in
   32-bit arithmetic. Every RAM view's pages hold the same delta target (the one 32 MiB RAM block),
   so the mirrors cost nothing extra. A page that nothing backs holds the delta that sends its
   addresses to [0, 1 MiB) of the Vita's address space, which no app maps: an access there faults
   at once, as an uncommitted guest page does on the other hosts.

   Each region the guest uses is one contiguous Vita block (guest_memory_vita.c), so an access that
   crosses a page boundary inside a region is fine. One that crosses from one region into another
   (only possible at a region's very edge) is not; guest_memory_vita.c logs when a commit makes two
   neighbouring pages non-contiguous. Written for this port; no third-party code. */
#ifndef DHD_VITA_GUEST_H
#define DHD_VITA_GUEST_H
#include <stdint.h>

#define VITA_PAGE_SHIFT 20
#define VITA_PAGES 4096u  /* every 32-bit address has an entry, so no access needs a range test */
#ifdef DHD_VITA_CORE_MODULE
/* In the core module (core.suprx): the table itself, next to the code that reads it on every access. */
extern uint32_t vita_page_delta[VITA_PAGES];
#else
/* In the app: the core module's table, bound at load (vita_core.c, vita_core_abi.h). */
extern uint32_t *vita_page_delta;
#endif

static inline __attribute__((always_inline)) void *vita_guest_pointer(uint32_t addr)
{
    return (void *)(uintptr_t)(addr + vita_page_delta[addr >> VITA_PAGE_SHIFT]);
}
/* The guest address of a host pointer into one of the guest's blocks (canonical RAM for RAM);
   0 for any other pointer. Out of line: host code calls it rarely. */
uint32_t vita_guest_address(const void *p);

#endif
