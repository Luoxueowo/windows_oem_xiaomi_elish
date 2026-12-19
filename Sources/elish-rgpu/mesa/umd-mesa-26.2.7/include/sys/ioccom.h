/* Windows cross-build shim for Mesa's DRM UAPI headers. */
#ifndef ELISH_MESA_SYS_IOCCOM_H
#define ELISH_MESA_SYS_IOCCOM_H

#if defined(_WIN32)
#ifndef _IOC
#define _IOC(dir, type, nr, size) (((dir) << 30) | (((size) & 0x3fff) << 16) | ((type) << 8) | (nr))
#endif
#ifndef _IO
#define _IO(type, nr) _IOC(0, (type), (nr), 0)
#endif
#ifndef _IOR
#define _IOR(type, nr, data_type) _IOC(2, (type), (nr), sizeof(data_type))
#endif
#ifndef _IOW
#define _IOW(type, nr, data_type) _IOC(1, (type), (nr), sizeof(data_type))
#endif
#ifndef _IOWR
#define _IOWR(type, nr, data_type) _IOC(3, (type), (nr), sizeof(data_type))
#endif
#else
#include_next <sys/ioccom.h>
#endif

#endif
