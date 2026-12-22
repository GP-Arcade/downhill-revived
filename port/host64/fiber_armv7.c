/* fiber.c's switch for 32-bit ARM (AAPCS, hard float: the PS Vita): r4-r11, the link register
   (where the switch returns), d8-d15 and FPSCR's control bits are callee-saved. Written in ARM
   state; callers in Thumb reach it through the linker's interworking (bl/blx to a %function).
   Written for the Vita port; no third-party code. */
#include <stdint.h>
#include <string.h>
#include "fiber_switch.h"

/* r0=&save, r1=resume. One 112-byte frame (8-byte aligned, as AAPCS keeps sp at calls):
     [sp+0]  r4 r5 r6 r7 r8 r9 r10 r11 lr   [sp+36] (pad)
     [sp+40] d8 .. d15                       [sp+104] FPSCR   [sp+108] (pad)
   A new fiber's frame returns (lr) into fiber_start with r4 holding fiber_entry's argument. */
__asm__(
".syntax unified\n"
".text\n"
".arm\n"
".globl fiber_switch_asm\n"
".type fiber_switch_asm,%function\n"
".p2align 2\n"
"fiber_switch_asm:\n"
"  sub sp, sp, #112\n"
"  stm sp, {r4-r11, lr}\n"
"  add r12, sp, #40\n"
"  vstm r12, {d8-d15}\n"
"  vmrs r2, fpscr\n"
"  str r2, [sp, #104]\n"
"  str sp, [r0]\n"
"  mov sp, r1\n"
"  ldr r2, [sp, #104]\n"
"  vmsr fpscr, r2\n"
"  add r12, sp, #40\n"
"  vldm r12, {d8-d15}\n"
"  ldm sp, {r4-r11, lr}\n"
"  add sp, sp, #112\n"
"  bx lr\n"
".size fiber_switch_asm, .-fiber_switch_asm\n"
".globl fiber_start\n"
".type fiber_start,%function\n"
".p2align 2\n"
"fiber_start:\n"
"  mov r0, r4\n"
"  mov lr, #0\n"            /* ends the frame chain for a backtrace */
"  blx fiber_entry\n"
"  udf #0\n"
".size fiber_start, .-fiber_start\n"
#ifdef __thumb__
".thumb\n"   /* back to the state the compiler left the file in */
#endif
);
void fiber_start(void);

void *fiber_frame(uintptr_t lo, uintptr_t hi, void *arg) {
    (void)lo;
    uint32_t *frame = (uint32_t *)(((hi - 16) & ~(uintptr_t)7) - 112), fpscr;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(fpscr));
    memset(frame, 0, 112);
    frame[0] = (uint32_t)(uintptr_t)arg;            /* r4 */
    frame[8] = (uint32_t)(uintptr_t)fiber_start;    /* lr: ARM state (bit 0 clear) */
    frame[26] = fpscr & ~0x9fu;                     /* control bits only, not the sticky flags */
    return frame;
}
