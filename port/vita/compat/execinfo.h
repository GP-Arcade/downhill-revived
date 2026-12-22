/* VitaSDK has no <execinfo.h>: the crash reports' backtrace is empty on the Vita (its own crash
   dumps, .psp2dmp in ux0:data, hold the stack). */
#ifndef DHD_VITA_COMPAT_EXECINFO_H
#define DHD_VITA_COMPAT_EXECINFO_H
static inline int backtrace(void **frames, int max) { (void)frames; (void)max; return 0; }
static inline void backtrace_symbols_fd(void *const *frames, int count, int fd) { (void)frames; (void)count; (void)fd; }
#endif
