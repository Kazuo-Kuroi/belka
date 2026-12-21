/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-20
 * SPDX-License-Identifier: MIT
 *
 * zsh's configuration for Belka, written by hand in place of the
 * config.h its configure script makes. The HAVE_ settings record what
 * mlibc, libcompat and the NetBSD terminfo library provide; the rest
 * sets Belka's paths and choices. Every module is linked into the
 * shell, so DYNAMIC stays undefined. See contrib/zsh/README.belka.
 */

#ifndef BELKA_ZSH_CONFIG_H
#define BELKA_ZSH_CONFIG_H

/* Paths and defaults. */
#define PASSWD_FILE "/etc/passwd"
#define DEFAULT_PATH "/usr/bin:/bin"
#define DEFAULT_FCEDIT "vi"
#define DEFAULT_READNULLCMD "more"
#define DEFAULT_TMPPREFIX "/tmp/zsh"
#define DEFAULT_HISTSIZE 30
#define GLOBAL_ZSHENV "/etc/zsh/zshenv"
#define GLOBAL_ZPROFILE "/etc/zsh/zprofile"
#define GLOBAL_ZSHRC "/etc/zsh/zshrc"
#define GLOBAL_ZLOGIN "/etc/zsh/zlogin"
#define GLOBAL_ZLOGOUT "/etc/zsh/zlogout"
/* No PATH_DEV_FD: there is no /dev/fd, so <(...) uses a named pipe. */
#define PATH_UTMPX_FILE "/var/adm/utmpx"
#define PATH_WTMPX_FILE "/var/adm/wtmpx"
#define MACHTYPE "x86_64"
#define OSTYPE "belka"
#define VENDOR "unknown"
#define MAX_FUNCTION_DEPTH 500

/* Features. */
#define CACHE_USERNAMES 1
#define CONFIG_LOCALE 1
#define JOB_CONTROL 1
#define MULTIBYTE_SUPPORT 1
#define RESTRICTED_R 1
#define USE_SUSPENDED 1
#define USE_DEV_PTMX 1
#define USE_LOCAL_H_ERRNO 1
#define USE_LSEEK 1

/* C library and compiler behaviour. */
#define STDC_HEADERS 1
#define PROTOTYPES 1
#define POSIX_SIGNALS 1
#define GETPGRP_VOID 1
#define GETCWD_CALLS_MALLOC 1
#define REALPATH_ACCEPTS_NULL 1
#define PRINTF_HAS_LLD 1
#define GWINSZ_IN_SYS_IOCTL 1
#define IOCTL_IN_SYS_IOCTL 1
#define LONG_IS_64_BIT 1
#define RLIM_T_IS_UNSIGNED 1
#define RLIMIT_VMEM_IS_AS 1
#define TGETENT_ACCEPTS_NULL 1
#define TGETENT_SUCCESS 1
#define ZSOCKLEN_T socklen_t
#define ICONV_CONST
/*
 * zsh includes <term.h> only beside a curses header; Belka has no
 * curses for it, so zshcurses.h is empty and <term.h> is NetBSD's
 * libterminfo's, which stands alone.
 */
#define ZSH_HAVE_CURSES_H 1
#define ZSH_HAVE_TERM_H 1

/*
 * mlibc's wait3() is a stub that only complains; its wait4() reports
 * resource usage, which the time keyword wants. <sys/wait.h> comes
 * first so that the macro leaves its declaration of wait3() alone.
 */
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/wait.h>
#define wait3(status, options, rusage) wait4(-1, (status), (options), (rusage))

/* The Telnet "synch" command zftp sends; mlibc's <arpa/telnet.h> lacks it. */
#ifndef SYNCH
#define SYNCH 242
#endif

/* What the C library and the terminfo library provide. */
#define HAVE_ALLOCA 1
#define HAVE_ALLOCA_H 1
/* #undef HAVE_BIND_NETDB_H */
/* #undef HAVE_BOOLCODES */
/* #undef HAVE_BOOLNAMES */
/* #undef HAVE_BRK */
/* #undef HAVE_BRK_PROTO */
#define HAVE_CANONICALIZE_FILE_NAME 1
/* #undef HAVE_CAP_GET_PROC */
#define HAVE_CLOCK_GETTIME 1
/* #undef HAVE_CURSES_H */
/* #undef HAVE_CYGWIN_CONV_PATH */
#define HAVE_DIFFTIME 1
#define HAVE_DIRENT_H 1
#define HAVE_DLCLOSE 1
#define HAVE_DLERROR 1
#define HAVE_DLFCN_H 1
/* #undef HAVE_DL_H */
#define HAVE_DLOPEN 1
#define HAVE_DLSYM 1
#define HAVE_ENDUTXENT 1
#define HAVE_ERAND48 1
#define HAVE_ERRNO_H 1
/* #undef HAVE_FACCESSX */
#define HAVE_FCHDIR 1
#define HAVE_FCHMOD 1
#define HAVE_FCHOWN 1
#define HAVE_FCNTL_H 1
#define HAVE_FIFOS 1
#define HAVE_FSEEKO 1
#define HAVE_FSTAT 1
#define HAVE_FTELLO 1
#define HAVE_FTRUNCATE 1
/* #undef HAVE_GDBM_H */
/* #undef HAVE_GDBM_OPEN */
/* #undef HAVE_GETCCHAR */
#define HAVE_GETCWD 1
#define HAVE_GETENV 1
#define HAVE_GETGRGID 1
#define HAVE_GETGRNAM 1
#define HAVE_GETHOSTBYNAME2 1
#define HAVE_GETHOSTNAME 1
/* #undef HAVE_GETIPNODEBYNAME */
#define HAVE_GETLOGIN 1
#define HAVE_GETPAGESIZE 1
#define HAVE_GETPWENT 1
#define HAVE_GETPWNAM 1
#define HAVE_GETPWUID 1
#define HAVE_GETRLIMIT 1
#define HAVE_GETRUSAGE 1
#define HAVE_GETTIMEOFDAY 1
/* #undef HAVE_GETUTENT */
#define HAVE_GETUTXENT 1
/* #undef HAVE_GETXATTR */
#define HAVE_GRANTPT 1
#define HAVE_GRP_H 1
#define HAVE_HTONS 1
/* #undef HAVE_ICONV */
/* #undef HAVE_ICONV_H */
#define HAVE_INET_ATON 1
#define HAVE_INET_NTOP 1
#define HAVE_INET_PTON 1
#define HAVE_INITGROUPS 1
/* #undef HAVE_INITSCR */
#define HAVE_INTTYPES_H 1
#define HAVE_IOCTL_PROTO 1
#define HAVE_ISBLANK 1
#define HAVE_ISINF 1
#define HAVE_ISNAN 1
#define HAVE_ISWBLANK 1
#define HAVE_KILLPG 1
#define HAVE_LANGINFO_H 1
#define HAVE_LCHOWN 1
/* #undef HAVE_LIBCAP */
/* #undef HAVE_LIBC_H */
/* #undef HAVE_LIBDL */
/* #undef HAVE_LIBGDBM */
/* #undef HAVE_LIBM */
/* #undef HAVE_LIBRT */
/* #undef HAVE_LIBSOCKET */
#define HAVE_LIMITS_H 1
#define HAVE_LINK 1
/* #undef HAVE_LOAD */
/* #undef HAVE_LOADBIND */
/* #undef HAVE_LOADQUERY */
#define HAVE_LOCALE_H 1
#define HAVE_LOG2 1
#define HAVE_LSTAT 1
#define HAVE_MEMCPY 1
#define HAVE_MEMMOVE 1
#define HAVE_MEMORY_H 1
#define HAVE_MKFIFO 1
#define HAVE_MKNOD_PROTO 1
#define HAVE_MKSTEMP 1
/* #undef HAVE__MKTEMP */
#define HAVE_MKTIME 1
#define HAVE_MMAP 1
#define HAVE_MSYNC 1
#define HAVE_MUNMAP 1
#define HAVE_NANOSLEEP 1
/* #undef HAVE_NCURSES_H */
/* #undef HAVE_NCURSES_NCURSES_H */
/* #undef HAVE_NCURSES_TERM_H */
/* #undef HAVE_NCURSESW_NCURSES_H */
/* #undef HAVE_NCURSESW_TERM_H */
/* #undef HAVE_NDIR_H */
#define HAVE_NETINET_IN_SYSTM_H 1
#define HAVE_NICE 1
/* #undef HAVE_NIS_LIST */
#define HAVE_NL_LANGINFO 1
#define HAVE_NTOHS 1
/* #undef HAVE_NUMCODES */
/* #undef HAVE_NUMNAMES */
#define HAVE_OPEN_MEMSTREAM 1
#define HAVE_OSPEED 1
#define HAVE_PATHCONF 1
/* #undef HAVE_PCRE_COMPILE */
/* #undef HAVE_PCRE_EXEC */
/* #undef HAVE_PCRE_H */
/* #undef HAVE_PCRE_STUDY */
#define HAVE_POLL 1
#define HAVE_POLL_H 1
#define HAVE_POSIX_OPENPT 1
/* #undef HAVE_PRCTL */
#define HAVE_PTSNAME 1
#define HAVE_PUTENV 1
#define HAVE_PWD_H 1
#define HAVE_READLINK 1
#define HAVE_REALPATH 1
#define HAVE_REGCOMP 1
#define HAVE_REGERROR 1
#define HAVE_REGEXEC 1
#define HAVE_REGFREE 1
/* #undef HAVE_RESIZE_TERM */
/* #undef HAVE_RLIMIT_AIO_MEM */
/* #undef HAVE_RLIMIT_AIO_OPS */
#define HAVE_RLIMIT_AS 1
#define HAVE_RLIMIT_CORE 1
#define HAVE_RLIMIT_CPU 1
#define HAVE_RLIMIT_DATA 1
#define HAVE_RLIMIT_FSIZE 1
/* #undef HAVE_RLIMIT_KQUEUES */
/* #undef HAVE_RLIMIT_LOCKS */
/* #undef HAVE_RLIMIT_MEMLOCK */
/* #undef HAVE_RLIMIT_MSGQUEUE */
/* #undef HAVE_RLIMIT_NICE */
#define HAVE_RLIMIT_NOFILE 1
/* #undef HAVE_RLIMIT_NPROC */
/* #undef HAVE_RLIMIT_NPTS */
/* #undef HAVE_RLIMIT_NTHR */
/* #undef HAVE_RLIMIT_POSIXLOCKS */
/* #undef HAVE_RLIMIT_PTHREAD */
/* #undef HAVE_RLIMIT_RSS */
/* #undef HAVE_RLIMIT_RTPRIO */
/* #undef HAVE_RLIMIT_RTTIME */
/* #undef HAVE_RLIMIT_SBSIZE */
/* #undef HAVE_RLIMIT_SIGPENDING */
#define HAVE_RLIMIT_STACK 1
/* #undef HAVE_RLIMIT_SWAP */
/* #undef HAVE_RLIMIT_TCACHE */
/* #undef HAVE_RLIMIT_UMTXP */
#define HAVE_RLIMIT_VMEM 1
#define HAVE_SBRK 1
/* #undef HAVE_SBRK_PROTO */
#define HAVE_SCALBN 1
#define HAVE_SELECT 1
/* #undef HAVE_SETCCHAR */
#define HAVE_SETEGID 1
#define HAVE_SETENV 1
#define HAVE_SETEUID 1
#define HAVE_SETGID 1
#define HAVE_SETLOCALE 1
#define HAVE_SETPGID 1
#define HAVE_SETPGRP 1
/* #undef HAVE_SETPROCTITLE */
#define HAVE_SETREGID 1
#define HAVE_SETRESGID 1
#define HAVE_SETRESUID 1
#define HAVE_SETREUID 1
#define HAVE_SETSID 1
#define HAVE_SETUID 1
#define HAVE_SETUPTERM 1
#define HAVE_SETUTXENT 1
/* #undef HAVE_SHL_FINDSYM */
/* #undef HAVE_SHL_LOAD */
/* #undef HAVE_SHL_UNLOAD */
#define HAVE_SIGACTION 1
/* #undef HAVE_SIGBLOCK */
/* #undef HAVE_SIGHOLD */
#define HAVE_SIGNGAM 1
#define HAVE_SIGPROCMASK 1
/* #undef HAVE_SIGRELSE */
/* #undef HAVE_SIGSETMASK */
/* #undef HAVE_SRAND_DETERMINISTIC */
#define HAVE_STDARG_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
/* #undef HAVE_STRCODES */
#define HAVE_STRCOLL 1
#define HAVE_STRERROR 1
#define HAVE_STRFTIME 1
#define HAVE_STRING_H 1
#define HAVE_STRINGS_H 1
/* #undef HAVE_STRNAMES */
#define HAVE_STRPTIME 1
#define HAVE_STRSTR 1
#define HAVE_STRTOUL 1
/* #undef HAVE_STRUCT_DIRECT_D_INO */
/* #undef HAVE_STRUCT_DIRECT_D_STAT */
#define HAVE_STRUCT_DIRENT_D_INO 1
/* #undef HAVE_STRUCT_DIRENT_D_STAT */
#define HAVE_STRUCT_RUSAGE_RU_IDRSS 1
#define HAVE_STRUCT_RUSAGE_RU_INBLOCK 1
#define HAVE_STRUCT_RUSAGE_RU_ISRSS 1
#define HAVE_STRUCT_RUSAGE_RU_IXRSS 1
#define HAVE_STRUCT_RUSAGE_RU_MAJFLT 1
#define HAVE_STRUCT_RUSAGE_RU_MAXRSS 1
#define HAVE_STRUCT_RUSAGE_RU_MINFLT 1
#define HAVE_STRUCT_RUSAGE_RU_MSGRCV 1
#define HAVE_STRUCT_RUSAGE_RU_MSGSND 1
#define HAVE_STRUCT_RUSAGE_RU_NIVCSW 1
#define HAVE_STRUCT_RUSAGE_RU_NSIGNALS 1
#define HAVE_STRUCT_RUSAGE_RU_NSWAP 1
#define HAVE_STRUCT_RUSAGE_RU_NVCSW 1
#define HAVE_STRUCT_RUSAGE_RU_OUBLOCK 1
#define HAVE_STRUCT_SOCKADDR_IN6_SIN6_SCOPE_ID 1
/* #undef HAVE_STRUCT_STAT_ST_ATIMENSEC */
/* #undef HAVE_STRUCT_STAT_ST_ATIMESPEC_TV_NSEC */
#define HAVE_STRUCT_STAT_ST_ATIM_TV_NSEC 1
/* #undef HAVE_STRUCT_STAT_ST_CTIMENSEC */
/* #undef HAVE_STRUCT_STAT_ST_CTIMESPEC_TV_NSEC */
#define HAVE_STRUCT_STAT_ST_CTIM_TV_NSEC 1
/* #undef HAVE_STRUCT_STAT_ST_MTIMENSEC */
/* #undef HAVE_STRUCT_STAT_ST_MTIMESPEC_TV_NSEC */
#define HAVE_STRUCT_STAT_ST_MTIM_TV_NSEC 1
#define HAVE_STRUCT_TIMESPEC 1
#define HAVE_STRUCT_TIMEZONE 1
/* #undef HAVE_STRUCT_UTMP */
/* #undef HAVE_STRUCT_UTMP_UT_HOST */
#define HAVE_STRUCT_UTMPX 1
#define HAVE_STRUCT_UTMPX_UT_HOST 1
#define HAVE_STRUCT_UTMPX_UT_TV 1
/* #undef HAVE_STRUCT_UTMPX_UT_XTIME */
/* #undef HAVE_SUPERROOT */
#define HAVE_SYMLINK 1
/* #undef HAVE_SYS_CAPABILITY_H */
#define HAVE_SYSCONF 1
/* #undef HAVE_SYS_DIR_H */
/* #undef HAVE_SYS_FILIO_H */
#define HAVE_SYS_MMAN_H 1
/* #undef HAVE_SYS_NDIR_H */
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_RESOURCE_H 1
#define HAVE_SYS_SELECT_H 1
#define HAVE_SYS_STAT_H 1
/* #undef HAVE_SYS_STROPTS_H */
#define HAVE_SYS_TIME_H 1
#define HAVE_SYS_TIMES_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_UTSNAME_H 1
#define HAVE_SYS_WAIT_H 1
/* #undef HAVE_SYS_XATTR_H */
#define HAVE_TCGETATTR 1
#define HAVE_TCSETPGRP 1
#define HAVE_TERMCAP_H 1
#define HAVE_TERM_H 1
/* #undef HAVE_TERMIO_H */
#define HAVE_TERMIOS_H 1
#define HAVE_TGAMMA 1
#define HAVE_TGETENT 1
#define HAVE_TIGETFLAG 1
#define HAVE_TIGETNUM 1
#define HAVE_TIGETSTR 1
#define HAVE_TIMELOCAL 1
#define HAVE_UNAME 1
#define HAVE_UNION_INIT 1
#define HAVE_UNISTD_H 1
/* #undef HAVE_UNLOAD */
#define HAVE_UNLOCKPT 1
#define HAVE_UNSETENV 1
/* #undef HAVE_USE_DEFAULT_COLORS */
#define HAVE_UTMP_H 1
#define HAVE_UTMPX_H 1
/* #undef HAVE_VARARGS_H */
#define HAVE_VARIABLE_LENGTH_ARRAYS 1
/* #undef HAVE_WADDWSTR */
#define HAVE_WAIT3 1
#define HAVE_WAITPID 1
#define HAVE_WCHAR_H 1
#define HAVE_WCTOMB 1
/* #undef HAVE_WGET_WCH */
/* #undef HAVE_WIN_WCH */
/* #undef HAVE_XW */

#endif /* !BELKA_ZSH_CONFIG_H */
