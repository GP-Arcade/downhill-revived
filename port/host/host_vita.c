/* The PS Vita host of host_api.h (port/host): the counterpart of host_posix.c and host_win32.c,
   for what has no portable answer; host_sdl.c has the rest, on SDL3 (which runs on the Vita) and
   the C library. The Vita can't protect pages or catch an access fault, so the fault guard is off
   (graphics.c then reads store-image transfers at once, as it does when the guard is missing).
   Written for the Vita port. */
#include "host_api.h"
#include "host_os.h"
#include "../include/guest.h"

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <SDL3/SDL.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Where everything of the game lives: the disc image, dhd.ini, saves, logs, the core module. The
   shared host takes the folder of the program's path for those (dhd.exe's folder on Windows). */
#define VITA_FOLDER "ux0:data/downhill"

unsigned long host_last_error(void) { return (unsigned long)errno; }

unsigned host_exe_path(char *out, unsigned size)
{
    int k = snprintf(out, size, "%s/dhd.self", VITA_FOLDER);
    return k > 0 && (unsigned)k < size ? (unsigned)k : 0;
}

void host_exit(int code)
{
    void host_log_drain(void);  /* port/hle/host.c: the last lines reach dhd.log */
    host_log_drain();
    sceKernelExitProcess(code);
    for (;;) {}
}

/* The callers (vu0_interp.c, ps2asm.c) speak MXCSR, as on arm64 (host_posix.c): its rounding
   control (bits 13-14: nearest, down, up, zero) is FPSCR's RMode (bits 22-23: nearest, up, down,
   zero), FTZ or DAZ is FZ (bit 24), and every exception reads as masked. */
static const unsigned rc_to_rmode[4] = {0, 2, 1, 3}, rmode_to_rc[4] = {0, 2, 1, 3};

unsigned host_fp_csr(void)
{
    uint32_t v;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(v));
    return 0x1F80u | rmode_to_rc[(v >> 22) & 3] << 13 | ((v >> 24) & 1 ? 0x8040u : 0);
}

void host_fp_set_csr(unsigned csr)
{
    uint32_t now, v = (uint32_t)rc_to_rmode[(csr >> 13) & 3] << 22 | (csr & 0x8040u ? 1u << 24 : 0);
    __asm__ volatile("vmrs %0, fpscr" : "=r"(now));
    if ((now & 0x07C00000u) != v) __asm__ volatile("vmsr fpscr, %0" :: "r"((now & ~0x07C00000u) | v) : "memory");
}

uint64_t host_cycles(void) { return (uint64_t)sceKernelGetProcessTimeWide() * 1000u; }

void host_putenv(const char *text)
{
    const char *eq = strchr(text, '=');
    char name[256];
    if (!eq || eq == text || (size_t)(eq - text) >= sizeof name) return;
    memcpy(name, text, (size_t)(eq - text));
    name[eq - text] = 0;
    host_putenv_s(name, eq + 1);
}

void host_putenv_s(const char *name, const char *value)
{
    if (!value || !*value) unsetenv(name);
    else setenv(name, value, 1);
}

/* No page protection and no fault handler on the Vita. */
int host_mem_protect(uint32_t at, uint32_t size, int protection) { (void)at; (void)size; (void)protection; return 0; }
int host_fault_guard(int (*on_fault)(uint32_t address)) { (void)on_fault; return 0; }
int host_fault_guard_here(void) { return 0; }

/* The app's code, for the crash reports' frames (the linker's own symbols). */
void host_code_range(uintptr_t *lo, uintptr_t *hi)
{
    extern char __executable_start[] __attribute__((weak)), etext[] __attribute__((weak));
    *lo = (uintptr_t)__executable_start;
    *hi = etext ? (uintptr_t)etext : 0;
    if (!*lo || !*hi) *lo = *hi = 0;
}

/* The heartbeat (autopad.c): a thread calls beat() every 30 s. */
static void (*heartbeat_beat)(void);
static int SDLCALL heartbeat_run(void *unused)
{
    (void)unused;
    for (;;) {
        SDL_Delay(30000);
        heartbeat_beat();
    }
    return 0;
}
void host_heartbeat_start(void (*beat)(void))
{
    heartbeat_beat = beat;
    SDL_Thread *t = SDL_CreateThread(heartbeat_run, "heartbeat", NULL);
    if (t) SDL_DetachThread(t);
}
uintptr_t host_heartbeat_eip(void) { return 0; }

void host_os_system(char *out, unsigned size)
{
    SceKernelFreeMemorySizeInfo info = {sizeof info};
    sceKernelGetFreeMemorySize(&info);
    snprintf(out, size, "PS Vita, ARM Cortex-A9 (armv7), free memory: main %u MiB, CDRAM %u MiB, phycont %u MiB",
             (unsigned)(info.size_user >> 20), (unsigned)(info.size_cdram >> 20), (unsigned)(info.size_phycont >> 20));
}

FILE *host_os_fopen(const char *path, const char *mode) { return fopen(path, mode); }
