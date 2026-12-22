/* VitaSDK has no <sys/ucontext.h>: the Vita delivers no fault signals to an app (its crashes go to
   the system's dump), so the shared host's crash handlers never run there. This is only what they
   name, so the shared file compiles unchanged. */
#ifndef DHD_VITA_COMPAT_SYS_UCONTEXT_H
#define DHD_VITA_COMPAT_SYS_UCONTEXT_H
typedef struct { struct { unsigned long arm_r[13], arm_sp, arm_lr, arm_pc; } uc_mcontext; } ucontext_t;
#endif
