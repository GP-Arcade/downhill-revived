/* The app's side of the core module (vita_core.c, vita_core_abi.h). */
#ifndef DHD_VITA_CORE_H
#define DHD_VITA_CORE_H
#include <stddef.h>
#include <stdint.h>
#include "vita_core_abi.h"
/* Loads and starts the module at path with the app's imports; 1 when it is bound, else 0 with a
   line for the player in error. */
int vita_core_load(const char *path, const VitaSymbol *imports, unsigned nimports, uint32_t api_hash,
                   char *error, size_t size);
void *vita_core_export(const char *name);   /* a wasm export or runtime entry by name, or NULL */
void *vita_core_instance(void);             /* the module's w2c_core */
const char *vita_core_built(void);          /* what the module was built from */
#endif
