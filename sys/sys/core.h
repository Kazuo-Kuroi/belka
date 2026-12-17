/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-17
 * SPDX-License-Identifier: MIT
 */

/*
 * Core files (kern/kern_core.c). A process killed by a signal whose
 * default action dumps core (SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGEMT,
 * SIGFPE, SIGBUS, SIGSEGV, SIGSYS, SIGXCPU, SIGXFSZ) writes "core" in
 * its current directory, unless RLIMIT_CORE is 0 or it runs set-id.
 *
 * A core file is ELF (ET_CORE, EM_X86_64): a PT_NOTE segment, then a
 * PT_LOAD for each mapping, in address order, with its protection as
 * p_flags. A mapping's contents follow, page-aligned, when they are in
 * the file (p_filesz == p_memsz); p_filesz is 0 for one left out: a
 * mapping of a file that is not writable (text, read-only data, which
 * are the file's), device memory, an unreadable mapping, or one past
 * RLIMIT_CORE. Pages of anonymous memory never touched are holes, and
 * read as zero.
 *
 * The notes are named CORE_NOTE_NAME, and their layouts are Belka's
 * (<sys/procfs.h>), not another system's:
 *   NT_PRPSINFO  struct prpsinfo, first;
 *   NT_PRSTATUS  struct prstatus, one per LWP, the one that took the
 *                signal first (pr_cursig is the signal); its registers
 *                are pr_reg (gregset_t, <sys/ucontext.h>'s order);
 *   NT_PRFPREG   after each NT_PRSTATUS: 512 bytes of its LWP's
 *                floating-point state, in FXSAVE's layout.
 */

#ifndef _SYS_CORE_H_
#define _SYS_CORE_H_

#define CORE_NOTE_NAME  "BELKA"

#define NT_PRSTATUS     1
#define NT_PRFPREG      2
#define NT_PRPSINFO     3

#define CORE_FPREGSZ    512

#ifdef _KERNEL
int core_dump(int);
#endif

#endif /* _SYS_CORE_H_ */
