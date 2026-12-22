/* NetBSD's <sys/cdefs.h> words these headers use; Belka's libc has none. */
#ifndef __BEGIN_DECLS
#ifdef __cplusplus
#define __BEGIN_DECLS   extern "C" {
#define __END_DECLS     }
#else
#define __BEGIN_DECLS
#define __END_DECLS
#endif
#endif
#ifndef __printflike
#define __printflike(f, a)      __attribute__((__format__(__printf__, f, a)))
#endif
#ifndef __scanflike
#define __scanflike(f, a)       __attribute__((__format__(__scanf__, f, a)))
#endif
#ifndef __va_list
#define __va_list               __builtin_va_list
#endif
