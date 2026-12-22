/* Included first in every app unit that touches wasm2c's runtime state (fiber.c, the launcher):
   the call-depth counter lives in the core module (vita_core_abi.h), so the app reaches it through
   the pointer vita_core.c binds. With WASM_RT_THREAD_LOCAL empty, wasm-rt.h's own declaration of
   the counter becomes the declaration of that pointer. */
#ifndef DHD_VITA_APP_CORE_H
#define DHD_VITA_APP_CORE_H
#include <stdint.h>
extern uint32_t *vita_call_stack_depth;
#define wasm_rt_call_stack_depth (*vita_call_stack_depth)
#endif
