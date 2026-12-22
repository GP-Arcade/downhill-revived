/* VitaSDK has no <sys/ioctl.h>; the shared host's POSIX log pipe isn't used on the Vita
   (host.c's Vita branch writes dhd.log directly). */
#ifndef DHD_VITA_COMPAT_SYS_IOCTL_H
#define DHD_VITA_COMPAT_SYS_IOCTL_H
#define FIONREAD 0x541B
static inline int ioctl(int fd, unsigned long request, ...) { (void)fd; (void)request; return -1; }
#endif
