# Belka Design Decisions

Decisions agreed before the first line of kernel code. Each entry states
the decision and, where it is not obvious, the reason. Later decisions are
appended with a date; a decision that is reversed is struck through and
the replacement is linked, not deleted.

Recorded 2026-11-07.

## Ground rules

- **Clean room.** Names and concepts already public through SVR4 and
  DDI/DKI books, manual pages, and ABI specifications may be reused
  (`vnode`, `VOP_*`, `queue_t`, `mblk_t`, `sv_wait`). Algorithms and data
  layouts are written fresh from behavioural descriptions. Structure
  layouts and constants are copied only where an ABI requires them.
- **Licence.** MIT. Every source file carries a header with the creation
  date, the Setsuna Software L.C. copyright line, and
  `SPDX-License-Identifier: MIT`.
- **Workflow.** One commit per coherent step on `main`. Nothing is pushed
  without an explicit request.

## Language and toolchain

- **C99** is the baseline. C11 features are not used.
- **GCC and Clang** are the primary compilers, but the kernel must not be
  locked to them. Every extension (inline assembly, attributes, builtins)
  lives behind `<sys/compiler.h>` or a machine-dependent header and has a
  portable fallback, usually an out-of-line routine in a `.S` file.
- Atomic operations and memory barriers are provided by
  `<machine/atomic.h>`, not `<stdatomic.h>`.
- Assembly uses AT&T syntax in `.S` files, so it builds with both the GNU
  assembler and Clang's integrated assembler.
- **GNU make** is the build tool.
- **Linker** (decided 2026-11-09): the illumos link-editor (`ld` and
  `libld`, from the SVR4 lineage UnixWare's linker shares) links the
  kernel and every user program, whichever compiler built them; see The
  link-editor below. GNU ld remains available (`LINKER=gnu`); lld is
  not used. It also links mlibc's shared `ld.so` (the runtime linker)
  and `libc.so`; see Shared libraries below.
- **Other licences:** code under a licence other than MIT, such as
  illumos's CDDL, may be used. It stays in its own clearly marked place
  (a separate repository like `contrib/mlibc`, or a directory named for
  the licence), keeps its files' licence and notices, and is never mixed
  into MIT files.
- **Python** is not used in the build (decided 2026-11-09). mlibc's
  meson build runs under muon and samurai, C implementations of meson
  and ninja.
- **Style:** `CODING_STYLE.md`, with **8-space** indentation (the
  examples in that file are authoritative over its section 8 text).

## Platform

- **x86-64 first.** Other architectures are added only after the x86-64
  port is stable on multiprocessors.
- **Boot:** the Limine boot protocol, under UEFI. BTX was considered and
  rejected: it is BIOS-only, 32-bit, and tied to the FreeBSD loader.
- **Platform layer:** a PSM-style module that owns ACPI, the local APIC
  and x2APIC, the I/O APIC, and HPET and TSC time. It is the seam future
  ports implement.
- **Test target:** QEMU `q35` with OVMF and KVM, at least 4 CPUs. Real
  hardware is deferred. See [qemu-setup.md](../qemu-setup.md).

## Core kernel

- **Synchronisation:** spinlocks that block interrupts, mutexes with
  priority inheritance, synchronisation variables, counting semaphores,
  and multi-reader locks. Lock order is documented as it is introduced,
  and a debug build checks lock assertions.
- **Execution model:** IRIX-style. The kernel is preemptible, device
  interrupts run as threads, and there is one run queue per CPU.
  MIPS-specific assumptions (software-managed TLB, ASID recycling by TLB
  cycling, K0/K1 segments, ll/sc windows) are discarded in favour of
  their x86-64 equivalents (PCID, INVLPG and shootdown IPIs, a direct
  map, locked instructions).
- **Processes:** the SVR4 model of a process holding one or more LWPs.
- **Virtual memory:** the SVR4 split of address space, segment drivers,
  anonymous memory, and a hardware address translation (HAT) layer, with
  IRIX behaviours on top: free pages keep their object identity and can
  be reclaimed by a fault, the page allocator is NUMA-aware, and TLB
  shootdown is lazy where it is safe.
- **VFS:** IRIX-style vnode and VFS layer, a unified page cache, and a
  small buffer cache for metadata.

## Physical memory (2026-11-07)

- **Buddy allocator** per memory node, orders 0 to 10 (4 KB to 4 MB),
  with every block aligned to its own size in physical memory, so the
  same allocator supplies 2 MB large pages. Interface:
  `page_alloc(order, flags)`, `page_alloc_node()`, `page_free()`.
- One `struct page` per managed frame, in a single array taken from the
  end of the largest usable segment. Free blocks never cross a segment
  boundary.
- Physical page 0 is never managed, so a zero physical address is never
  valid.
- Memory the boot loader marks reclaimable is registered as deferred
  segments and released once every processor runs on the kernel's own
  tables and stacks (`page_release_deferred()`).
- **Still to come:** a cache list that keeps freed file and anonymous
  pages' identity (the IRIX behaviour), per-node locks, and nodes from
  ACPI SRAT.

## Multiprocessor start-up and spin locks (2026-11-07)

- **Spin locks** are test-and-test-and-set. Acquiring raises to splhi
  and returns the previous level as a cookie (`s = spin_lock(&l)`,
  `spin_unlock(&l, s)`), and interrupts stay enabled between attempts
  when they were enabled on entry, as in IRIX. Queued locks were
  rejected because they cannot let interrupts in while waiting. Locks
  record their holder; recursion, a foreign release, and a wait of 2^32
  polls panic.
- **Interrupt levels:** `splhi()` and `splx()` only. Device interrupts
  will be threads, so device priorities collapse into splhi.
- **Secondary processors** are started through the Limine MP feature.
  Each gets a 16 KB kernel stack and three interrupt stacks from the page
  allocator, its own GDT and TSS, and a `cpu_info` in
  `cpu_info_store[]`.
- **Panic** stops every other processor and bypasses the console lock.
- Lock order is kept in [lock-order.md](lock-order.md).

## Kernel page tables (2026-11-07)

- The machine-dependent layer is called the **HAT**, after System V
  (`<vm/hat.h>`). Only the kernel address space exists so far.
- **Layout** (`<machine/vmparam.h>`): the lower half is empty in the
  kernel's tables, so stray low addresses fault. The kernel half holds
  the direct map at the boot loader's base (so pointers made before the
  switch stay valid), a 512 GB kernel virtual area for run-time
  mappings, and the kernel image at its link address.
- All 256 kernel-half PML4 entries are populated at boot and never
  change; user address spaces will share them by copying.
- **Only RAM is direct-mapped**, write-back, with 1 GB, 2 MB, or 4 KB
  pages as alignment allows. Holes stay unmapped so device memory is
  never mapped cacheable by accident. Device memory goes in KVA with
  `HAT_NOCACHE` or `HAT_WCOMBINE`.
- **W^X**: kernel text is read-only and executable, read-only data is
  not writable or executable, data and bss are not executable, and the
  direct map is not executable. Every kernel mapping is global.
- The PAT is programmed explicitly on every processor, to the layout
  the Limine protocol documents.
- **TLB shootdown** of KVA mappings goes through `smp_call_all()` until
  IPIs exist; new mappings need no flush.
- Boot loader strings are copied into `bootinfo`, and the RSDP is kept
  as a physical address, so nothing points into loader memory after it
  is reclaimed.

## Interrupts, clock, and IPIs (2026-11-07)

- **Local APIC** in x2APIC mode when the bootstrap processor supports
  it, else xAPIC through an uncached fixed KVA mapping; all processors
  use the same mode. The 8259s are remapped to 0x20 and fully masked.
- **Vectors** (`<machine/intrdefs.h>`): 0x30-0xef for devices later,
  0xf0 timer, 0xf1 action IPI, 0xfe APIC error, 0xff spurious. Vectors
  32-255 have 16-byte stubs that all enter `trap()`.
- **Clock:** the TSC and APIC timer are calibrated against PIT channel
  2 (median of five 10 ms intervals). Every processor runs a periodic
  APIC tick at HZ = 100; the bootstrap processor's also drives the
  machine-independent `clock()` and `lbolt`. `drv_usecwait()` is
  TSC-based. HPET or CPUID frequency leaves will be needed on hardware
  without a PIT.
- **Cross-processor actions** follow IRIX: a per-processor FIFO of
  function calls, posted with `cpu_action()` plus an IPI and run at
  splhi. `smp_call_all()` is built on them. Every waiter serves its own
  queue while it waits, so overlapping and nested calls, even from
  interrupt context, complete.
- **Halting** sets a flag and sends an NMI to every other processor;
  the NMI handler halts when the flag is set.
- **Idle** processors sleep with `sti; hlt` and wake for ticks and
  IPIs. Interrupt handlers run with interrupts disabled and do not nest.
  Device interrupts will be dispatched to interrupt threads.

## Kernel memory allocation (2026-11-08)

- **Interface:** `kmem_alloc()`, `kmem_zalloc()`, and `kmem_free()` with
  the System V DDI contract (the size is passed again on free, flags
  `KM_SLEEP` and `KM_NOSLEEP`), and fixed-size object zones with the
  IRIX `kmem_zone_*` names.
- **Zones** are slab allocators: slabs of 2^order pages from the page
  allocator, in the direct map, header at the end, every page pointing
  at its slab through `p_private`. One empty slab is kept per zone.
- **kmem_alloc** serves 28 size classes up to 4 KB from zones, 16-byte
  aligned; larger requests get whole pages, page aligned.
- **Until the kernel can wait for memory**, `KM_SLEEP` failure panics.
- **Debugging is always on:** per-slab allocation bitmaps catch double
  frees and foreign pointers; free objects are poisoned and checked on
  reuse to catch writes after free.
- **KVA** above the fixed mappings is handed out by `kva_alloc()`, a
  first-fit list of free ranges, to be replaced by a vmem-style arena
  when use grows.
- **Kernel stacks** are 16 KB in KVA with an unmapped guard page below;
  an overflow double faults onto an IST stack and panics. Secondary
  processors start on a one-page direct-map hatch stack, switch to the
  kernel's tables there, then move to their guarded stack. The
  bootstrap processor's own boot stack is still in `.bss` without a
  guard.
- **Not yet:** per-processor object caches (magazines), constructors,
  zone reclaim under memory pressure.

## Threads, scheduling, and sleeping locks (2026-11-08)

- **kthreads** (`<sys/kthread.h>`) are what the scheduler runs; user
  LWPs will be built on them. Each has a guarded 16 KB stack. Exited
  threads are freed by a reaper thread, because a thread cannot unmap
  its own stack and a context switch cannot do a TLB shootdown.
- The boot context becomes **thread0**, bound to processor 0. Each
  processor has an **idle thread**; on secondary processors it is the
  start-up context. Idle processors steal work from the others, and so
  does a busy one whose thread's time slice ends with nothing as good
  queued locally, taking a thread of at least that priority (without
  that, a spinning thread could keep one processor while equal or better
  threads waited behind another's work indefinitely).
- **Priorities** 0-127, higher more urgent. One run queue per
  processor with a bitmap of non-empty priorities. Equal priorities
  share by a 10-tick slice; a preempted thread returns to the head of
  its priority, a yielding or expired one to the tail (IRIX). A
  preempted thread keeps the rest of its slice: given a new one, a
  thread interrupted more often than once a slice never reached a slice
  end, so its class never lowered it and it kept the processor (fixed
  2026-11-13; the self-test now runs the fair-share cases with a
  7-tick preemptor).
- **Preemptible kernel:** a pending reschedule is taken on the way out
  of any interrupt that arrived at spl0. Wakeups on the local processor
  use a self-IPI so the switch happens as soon as interrupts are on.
- **Context switch locking:** the leaving thread's `kt_lock` is held
  until the processor is off its stack, satisfying the IRIX rule that a
  thread's previous processor must leave its stack before another runs
  it. A dispatcher that finds a better thread whose lock is momentarily
  held re-arms the reschedule rather than waiting for the next slice.
- **Wakeup placement:** the last processor if idle, else any idle
  processor, else the last one. Bound threads always go home, and a
  running thread that binds itself elsewhere migrates at once.
- **Sleeping locks** (`<sys/synch.h>`), with IRIX names: `mutex` with
  ownership handoff and one-level priority inheritance, `sv`
  synchronisation variables, counting `sema` (`psema`/`vsema`), and
  `mrlock` (waiting writers block new readers; a releasing writer admits
  all waiting readers). Sleeping is two-phase so a sleeper never holds
  an object lock and its own thread lock together.
- **Callouts:** System V `timeout()`, `untimeout()`, and `delay()`, on
  one sorted list run from the bootstrap processor's tick.
- **Not yet:** gang, batch, and frame scheduling, transitive priority
  inheritance, per-processor callouts, and timed or interruptible sleeps.

## ACPI, the I/O APIC, and interrupt threads (2026-11-08)

- **ACPI static tables** only (`sys/dev/acpi`): the RSDP is validated,
  the XSDT (or RSDT) walked, and every table with a good checksum
  mapped read-only for good. Fields are read with byte-wise
  little-endian helpers, never structure overlays. There is no AML
  interpreter yet, so PCI interrupt routing (`_PRT`) is not available.
- **MADT** gives the local APICs (cross-checked against the processors
  that start), the I/O APICs, and ISA interrupt overrides; **FADT** gives
  the reset register, which `mdboot(AD_BOOT)` uses before falling back
  to the keyboard controller.
- **I/O APIC:** all pins start masked; each routed GSI gets its own
  vector from 0x30-0xef, delivered to the bootstrap processor in
  physical mode. Spreading interrupts over processors comes later.
- **Interrupt attachment** uses the NetBSD names (`intr_establish`,
  `intr_disestablish`) for the planned driver model. Lines may be
  shared; handlers return whether they claimed the interrupt.
- **Interrupt threads (IRIX):** by default the hardware interrupt masks
  a level-triggered line and wakes the source's thread at `PRI_INTR`
  (100), which runs the handlers and unmasks the line, so handlers can
  take mutexes. `INTR_FAST` runs a handler in the hardware interrupt.
- **Test device:** the CMOS RTC's periodic interrupt (ISA IRQ 8).

## Scheduling classes (2026-11-08)

- **Organisation** after UnixWare: a class operations vector (enter,
  leave, tick, slice expiry) per class, all mapping onto the one
  dispatcher priority scale. **Policies** after IRIX.
- **SCHED_TS**, fair-share time sharing (the IRIX weighted tree): two
  dispatch levels only, `PRI_TS_CREDIT` (2) and `PRI_TS_OVER` (1). Each
  job has a weight from the IRIX table (`w[1] = 1000`,
  `w[i+1] = w[i] + w[i]/10`) and a microsecond balance. Each tick debits
  the running job; once per tick, on a rotating processor, the debits
  are returned to active jobs in proportion to weight, and threads move
  between the levels by the sign of their balance. Credit is capped at
  two slices per thread. Threads joined with `ts_join()` share a job, as
  the threads of a process will.
- **Deviations from a literal reading:** a running thread is not lowered
  by redistribution, only at the end of its slice (IRIX does the same);
  and within a time-share level the run queue orders threads by when
  their last turn ended, because whole jobs move between levels at once
  and job list order would otherwise starve one of a job's threads. A
  turn ends when a thread sleeps, yields, or uses up its slice, not when
  it is preempted, and the time is taken before it is queued again;
  stamped after, an expired thread was sorted by its previous turn and
  could run again ahead of the other threads of its job.
- **SCHED_RR / SCHED_FIFO:** fixed priorities from `PRI_TS_BOOST` (3) up;
  RR is sliced among equals, FIFO never. Kernel threads default to RR;
  interrupt threads are FIFO at `PRI_INTR`.
- **IRIX lock rules:** only RR/FIFO ("priority scheduled") waiters are
  ordered by priority on sleep queues and cause inheritance; time-share
  waiters queue FIFO behind them. A time-share thread handed a mutex is
  boosted to `PRI_TS_BOOST` until it releases it.
- **Not yet:** a `priocntl`/`schedctl` system call interface, nice
  values from user processes, batch (Miser), gang, and the frame
  scheduler.

## PCI and virtio (2026-11-08)

- **Configuration space** through ECAM from the ACPI MCFG table, each
  bus's megabyte mapped uncached on first use; the legacy 0xcf8/0xcfc
  mechanism if there is no MCFG.
- **Enumeration** walks from bus 0 through PCI-to-PCI bridges, sizes
  BARs with decoding off, and keeps the firmware's assignments.
- **MSI-X** is the interrupt mechanism for PCI devices (no AML, so no
  `_PRT` routing for INTx yet). Each entry gets its own vector and
  interrupt thread through `intr_establish_msi()`, delivered to the
  bootstrap processor.
  Superseded in part (2026-11-25): INTx is routed by the `_PRT`, through
  uACPI; see "ACPI through uACPI: INTx, the 82540EM, and power-off".
  The bootstrap-CPU policy was superseded by
  [MSI and MSI-X interrupt affinity](#msi-and-msi-x-interrupt-affinity-2026-11-26).
- **Drivers** match from a static table for now; the names (match,
  attach, softc) are chosen to grow into the planned NetBSD-style
  autoconfiguration.
- **Virtio**: the modern (1.x) PCI interface only, located through the
  vendor capabilities; transitional devices work through it, legacy-only
  ones are refused. Split virtqueues of up to 128 entries, rings in
  page-allocator pages, one MSI-X vector per queue. Buffers are
  translated page by page, so any kernel virtual address works.
- **virtio-blk** (`vioblk`) registers as `vd0`, `vd1`, ... in a minimal
  block device registry (`<sys/blkdev.h>`): synchronous read, write, and
  flush, split at 64 KB. The buffer cache and asynchronous I/O come with
  the VFS.
- **errno** values (`<sys/errno.h>`) are the System V i386 ABI numbers
  as UnixWare uses them.
- **Test disk:** `tools/mkdisk.c` writes an 8 MB image with a
  per-sector pattern; every QEMU run attaches it as a modern-only
  virtio-blk device.

## VFS and tmpfs (2026-11-08)

- **Interfaces** after System V/UnixWare: `struct vnode` with a
  `vnodeops` vector and `VOP_*` macros, `struct vfs` with `vfsops`,
  `vfssw` by name, `uio`/`iovec`, `vattr` with `va_mask`, `cred`, and
  `dirent`. File mode bits and open flags take the System V values.
- **Concurrency contract** after IRIX: the generic layer holds a vnode
  reference across every operation and takes no vnode lock; each file
  system serialises itself. `VOP_INACTIVE` runs with no locks and
  `VINACT` set.
- **Pathname lookup** follows the UnixWare rules (limits 1024/255/20,
  `EINVAL` for the parent of `/` and for a last component that is the
  parent, trailing slashes ignored, `..` at the root stays, `..` at a
  mounted root crosses out, mount points crossed downward, an empty
  link means `.`). Mounting over a file system root is `EBUSY`.
- **Name cache** in the generic layer (IRIX), names up to 31 bytes, no
  negative entries. **Deviation:** entries hold vnode references, the
  classic System V model, because IRIX's soft references depend on its
  global vnode cache; name-space changes purge what they change.
- **Vnodes belong to their file system** for now. The IRIX global vnode
  cache, with free lists and reclaim, comes with the first on-disk file
  system, together with the buffer cache and the unified page cache.
- **tmpfs** is the root file system until ext2: per-mount mutex for the
  name space, per-node mrlock for data, pages from the page allocator
  with holes, a per-mount page limit (`ENOSPC`), and nodes freed at
  their last reference once unlinked.
- **No time-of-day clock yet:** file times count from boot.
- **Kernel file API** (`vn_open`, `vn_rdwr`, `vn_mkdir`, ...) by path;
  system calls will be thin layers over it.

## Buffer cache and ext2 (2026-11-08)

- **Buffer cache** (`<sys/buf.h>`, `kern/vfs_bio.c`) with the System V
  interface: `getblk`, `bread`, `bwrite`, `bdwrite`, `brelse`, plus
  `bflush` and `binval` per device. Buffers are keyed by device and
  512-byte sector, hashed, and kept on one LRU free list; they are
  allocated on demand up to a fixed limit, and a dirty buffer is written
  before it is reused. A `bdflush` thread writes delayed buffers once
  they are 3 seconds old. The cache sits below the file systems only;
  the unified page cache is still to come.
- **ext2** (`sys/fs/ext2fs`) is a fresh MIT implementation of the public
  ext2 revision 1 format. It takes NetBSD's `ext2fs` as its model for
  the file split, function names, and allocation policy (directories
  spread to groups with free space, file blocks near the previous one),
  but no code is copied from it. This replaces the earlier plan to port
  the BSD sources.
- **ext2 features:** `filetype`, `sparse_super`, `large_file`
  read-write; `dir_index` directories are read linearly and lose their
  index flag when changed, which e2fsck accepts and can rebuild;
  `resize_inode` and `ext_attr` are tolerated, and an inode with an
  extended attribute block is never freed. An unknown read-only
  compatible feature, or a file system not cleanly unmounted, mounts
  read-only; an unknown incompatible feature refuses the mount.
- **ext2 locking:** a per-mount mutex covers the name space, block and
  inode allocation, the superblock and group descriptors, and the
  in-core inode table; a per-inode mrlock covers file data. The mrlock
  is taken first.
- **Inodes** live in a per-mount hash table. The IRIX global vnode cache
  is still deferred; a per-mount table is enough until there is memory
  pressure to reclaim under.
- **Time of day** comes from the CMOS real-time clock at boot (assumed
  UTC, century 20xx); `gethrestime()` adds the ticks since. File times
  are now real.
- **Sleep and wakeup, revised:** a dequeued sleeper stays blocked until
  the waker calls `wakeup_thread()`, which clears the wait channel and
  wakes it in one step under the sleeper's thread lock. The waker drops
  the object's lock first, but keeps interrupts blocked until the wakeup.
  This closes a race in which a slow waker could wake a thread out of a
  later, unrelated sleep. It also lets a sleeper free the object it
  slept on as soon as it wakes, such as an I/O request or an on-stack
  semaphore. Sleep queues have their own links, apart from the run
  queues, because a thread that has queued itself can still be
  preempted before it sleeps. `delay()` uses an on-stack callout and
  never allocates.
- **Tests:** two ext2 images (1 KB and 4 KB blocks) are built by
  `mke2fs` before every QEMU boot. The kernel tests them, then leaves
  files behind. After `make test`, the host checks both images with
  `e2fsck -fn` and reads those files back with `debugfs`.

## Vnode cache and page cache (2026-11-08)

- **Global vnode cache** (IRIX): shared vnodes come from `vn_alloc()`
  and are never freed, so a pointer to one always points at a vnode, and
  `v_number` says whether it is still the same one. An unreferenced
  vnode keeps its identity and pages on one of four free lists: at the
  tail if still cached, at the head if empty. `vn_rele()` picks the
  shorter of two lists by rotor.
- **Reuse policy:** `vn_alloc()` builds a new vnode while there are
  fewer than `vn_minvn` (512), or fewer free vnodes than vnodes in use.
  This is the policy IRIX actually applies, since its coin-flip branch
  never runs. Otherwise it tries up to four free ones, least recently
  freed first. It skips vnodes with dirty pages, and any whose file
  system refuses `VOP_RECLAIM` without waiting, so it may be called with
  a file system lock held.
- **Deviation:** no shaking yet. Vnodes are not handed back to the
  zone, so IRIX's epoch check is unnecessary. Shaking comes with the
  pager.
- **Inactivation:** `VOP_INACTIVE` returns `VN_INACTIVE_CACHE` or
  `VN_INACTIVE_NOCACHE`. A reference taken while it runs keeps the
  vnode off the free lists. A release during it (`VREINACT`) makes it
  run again.
- **Private vnodes** stay for file systems whose node is the only copy
  of the data (tmpfs). They are embedded and freed with the node, and
  their pages never go on the cache lists.
- **Name cache:** the System V references are replaced by IRIX-style
  soft references (pointer plus `v_number`). A hit takes a real
  reference with `vn_get()` under the cache lock, and a stale entry is
  dropped.
- **Page cache** (`<vm/pvn.h>`), per vnode as in IRIX: each vnode hashes
  its own pages by page number, in a table that doubles as the file
  grows (eagerly, rather than IRIX's lazy rehash).
  - A page is held while in use. A clean page nobody holds keeps its
    identity on its node's cache list, oldest first, where a lookup
    takes it back with no I/O.
  - The allocator recycles cache pages only when the buddy lists cannot
    satisfy a request, so free memory and the page cache are one pool.
  - Recycling follows the IRIX order inversion: mark the page and hold
    the vnode's cache under the node lock, then unhash it under the
    vnode lock.
  - Busy pages (being filled or written) make lookups wait.
- **Write-back:** dirty pages sit on their vnode's dirty list, and dirty
  vnodes on a global list. `bdflush` writes back vnodes dirty for 3
  seconds through `VOP_PUTPAGE`; sync, `fsync` and unmount write back
  everything. Unmount then reclaims the file system's cached vnodes
  before calling `VFS_UNMOUNT`.
- **ext2 file data** moved from the buffer cache to the page cache. It is
  read and written straight to the device, coalescing adjacent blocks.
  The buffer cache keeps metadata, directories and symbolic links.
  - The write path fills a page before allocating a block under it, so
    a new block reads as the hole it was.
  - Truncation zeroes the tail of the last page and tosses the pages
    past it before freeing blocks.
  - A block reallocated as file data has any stale buffer discarded
    (`binvalblk`).
  - In-core inodes now live as long as their vnode's identity.
    `ext2fs_reclaim` drops them, under `em_lock`. When the caller of
    `vn_alloc` already owns that lock (ext2's own `vget`), the reclaim
    proceeds under it, so one busy file system can reuse its own vnodes.
- **tmpfs** keeps file data in its private vnodes' page caches, ready
  for mapping later.
- **Not yet:** clustering and read-ahead, vnode shaking, and a pager to
  clean pages under memory pressure.

## User processes (2026-11-08)

- **System calls** enter through `syscall` and leave through `sysretq`.
  `iretq` is used instead whenever the frame no longer describes an
  ordinary user context (exec, or a non-canonical %rip), and whenever
  its %rcx and %r11 are not the %rip and %rflags that `sysretq` would
  leave in them: a context loaded by `setcontext` (how a signal handler
  returns) or a signal frame must give every register back. A handler
  that returned to code stopped by an interrupt used to find those two
  registers overwritten (fixed 2026-11-12). `md_syscall_return` keeps
  %r11 equal to the flags it sets, so ordinary calls stay on `sysretq`.
  - The native table uses UnixWare's numbers, with arguments in %rdi,
    %rsi, %rdx, %r10, %r8 and %r9.
  - Results follow the System V convention: on success the carry flag is
    clear and %rax and %rdx hold two values (%rdx defaults to the
    caller's own); on failure the carry is set and %rax holds the errno.
  - fork returns the other process's id, with 1 in %rdx in the child.
    getpid returns the parent's id in %rdx. The old wait returns the pid
    and status word.
  - Numbers without a handler fail with EINVAL; UnixWare would also post
    SIGSYS, which comes with signals.
- **The calls so far:** exit, fork and fork1, read, write, pread,
  pwrite, open, creat, close, lseek, dup, fcntl, ioctl (always ENOTTY),
  getdents, stat, lstat and fstat (a native 64-bit `struct stat`),
  link, unlink, rename, symlink, readlink, mkdir, rmdir, chdir, fchdir,
  chmod, access, umask, ftruncate, sync, exec and execve, wait and
  waitsys, brk, mmap, munmap, mprotect, getpid, getuid, getgid, time,
  gettimeofday, uname, and `__lwp_private`, which sets the %fs base.
- **Processes and LWPs** are separate structures from the start (SVR4).
  Each LWP runs on a kthread of its own that joins its process's
  fair-share time-sharing job on entry (see "LWPs" below).
  - Process 0 stands for the kernel; its children are the processes it
    starts with `proc_spawn()`, which are given the console on fds 0 to 2.
  - Orphans go to process 0, which reaps them as they exit; there is no
    init yet.
  - Without signal delivery, a fatal fault ends the process with the
    status of being killed by the signal UnixWare would send: SIGSEGV
    for an unmapped or protected address, SIGBUS for an object error,
    SIGFPE, SIGILL and SIGTRAP. A note goes to the console.
- **exec** runs static ELF-64 executables only.
  - Each `PT_LOAD` is a private file mapping, so the text is the page
    cache's own pages, and the bss is demand-zero.
  - The stack is all of `VM_STACK_SIZE` (8 MB), demand-zero, below
    `USRSTACK`, mapped at exec as in UnixWare.
  - The initial stack follows the AMD64 psABI, and the auxiliary vector
    is always present.
  - Errors after the new image replaces the old kill the process.
- **Address spaces** follow SVR4: a sorted segment list over a HAT,
  with the IRIX address-space mrlock (faults shared, layout changes
  exclusive).
  - `seg_vn` maps files and anonymous memory, private or shared. Shared
    writable file mappings are refused until pages written through a
    mapping can be written back.
  - Anonymous memory is the SVR4 anon layer: refcounted anons in
    per-segment maps. fork shares them and write-protects both sides;
    the first write copies.
  - Without swap an anon simply owns its page; page identity apart from
    swap (anonfs) comes with paging.
    Superseded (2026-11-29): an anon's page may be out on swap; see
    [Swap and paging](#swap-and-paging-2026-11-29).
- **An anon page is never freed while mapped:** every path unloads a
  translation before releasing the anon behind it, the copy-on-write
  fault included. Unloading then tells a page-cache page (whose hold
  the mapping releases) from an anon page by the page's identity.
- **read and write fault their user buffer in** before calling the file
  system, so the copy inside cannot fault into `VOP_GETPAGE` while the
  file system holds its own locks.
  Since paging, they also soft-lock the address space for the transfer;
  see [Swap and paging](#swap-and-paging-2026-11-29).
- **Mapped page-cache pages** are held by their mappings. A file with
  mappings cannot be truncated (ETXTBSY), so truncation never meets a
  mapped page. A reverse map comes with the pager.
  The reverse map came with the pager, for anonymous pages; see
  [Swap and paging](#swap-and-paging-2026-11-29).
- **User page tables:** each address space has a PML4 sharing the
  kernel half. Its translations are non-global, so a %cr3 load flushes
  them. Each hat records which processors have it loaded, and
  invalidations go only to those.
  - Kernel threads run on the kernel's tables, so a dead address space
    is loaded nowhere.
  - SMEP is enabled where present. SMAP is not, since it needs
    `stac`/`clac` around the copy routines.
- **User state** is switched eagerly: FPU and vector registers with
  XSAVE (x87, SSE, AVX) or FXSAVE, a page per LWP, plus the %fs base.
  - The kernel is built without SSE, so the registers only ever hold user
    state.
  - An LWP's user trap frame sits at the top of its kernel stack, where
    TSS.RSP0 points while it runs.
- **copyin, copyout and copyinstr** check the range against the end of
  user space and set a per-thread recovery point. A fault there is
  resolved through the address space when it can be; otherwise the
  routine returns EFAULT.
- **NMI, double fault and machine check** decide on swapgs from
  `MSR_GSBASE`, since they can arrive between a swapgs and the return
  to user mode.
- **Tests:** small freestanding programs (`usr/tests`) are built with
  the host compiler against the kernel's own ABI headers and put in
  `/bin` of the test images.
  - `utest` checks the calls from the inside: fork and copy on write
    (both directions), exec with argv, envp and auxv, every fault kind,
    files, mmap, the FPU state across preemption, and TLS.
  - The kernel runs it alone and four at a time, twice. Afterwards the
    objects processes use (proc, lwp, file, as, seg, anon, hat, and so
    on) must be back to their earlier counts, pages may grow only by kmem
    high-water slack, and the file system must still unmount.
  - A kernel-side unit test drives the address-space layer directly:
    faults, a split by unmapping a hole, protection, and fork's
    copy-on-write.
  - `test-fault` and `test-apfault` now require the panic they provoke,
    so an unrelated panic can no longer pass as the expected one.
- **Not yet:** init and sessions, device special files (the console is
  a private vnode). (Resource limits came on 2026-11-12, and
  credentials on 2026-11-13, below.)

## Signals (2026-11-08)

- **Numbers and flags** are UnixWare's: 34 signals (`SIGCLD` 18, `SIGSTOP`
  23, `SIGCONT` 25, ...), the `sigaction` flag values, and the old
  multiplexed `signal` call (48) with its sigset, sighold, sigrelse,
  sigignore and sigpause bits. The structures (`sigset_t` of 128 bits,
  `struct sigaction`, `stack_t`, `siginfo_t`, `ucontext_t`) use native
  amd64 layouts.
- **Posting** follows UnixWare: a pending signal is not posted again and
  keeps its first `siginfo`; SIGCONT cancels pending stops and a stop
  cancels a pending SIGCONT; ignored signals are discarded.
- **Delivery** happens on every return to user mode (system call,
  exception, interrupt). The LWP takes SIGKILL first, then the
  highest-numbered pending signal it does not hold, as UnixWare's
  `signext` does; at most one handler frame is built per return.
  - The handler runs with its `sa_mask` and the signal itself held
    (unless `SA_NODEFER`). `SA_RESETHAND` resets the action, except for
    SIGILL, SIGTRAP and SIGPWR.
  - Default actions: terminate, ignore (SIGCONT, SIGCLD, SIGPWR,
    SIGWINCH, SIGURG, SIGWAITING, SIGLWP, SIGAIO), or stop (SIGSTOP,
    SIGTSTP, SIGTTIN, SIGTTOU).
  - There are no core files yet, so a fatal signal reports `CLD_KILLED`,
    which is what UnixWare reports when no core is written.
- **The handler frame** follows the psABI.
  - The handler is called as `handler(sig, siginfo_t *, ucontext_t *)`
    below the red zone or on the alternate stack. `siginfo` is passed
    only with `SA_SIGINFO`, and the handler starts with clean FPU state.
  - Its return address is the library trampoline registered as
    `sigaction`'s fourth argument (after UnixWare's `p_sigactret`), or a
    non-canonical value. The trampoline returns through `setcontext`
    (call 100) with the context from %rbx.
- **setcontext** validates everything it loads: user selectors, user-only
  rflags bits, a user %rip and %fs base, and an FPU image cleaned of
  any XSAVE header or MXCSR bits the processor would refuse.
  `__lwp_private` checks its address the same way.
- **Interrupted calls** return EINTR, or ERESTART (91) when the handler
  has `SA_RESTART`; the library reissues the call, as UnixWare's does.
  - A wait rescans its children before giving up, so the SIGCHLD of the
    very child it waits for cannot hide that child's exit.
  - A stop and continue during pause, sigsuspend or wait just resumes
    the wait.
- **Interruptible sleeps** (`sv_wait_sig`, `sv_wait_mutex_sig`) record
  the object's lock, so a poster can take the sleeper off its queue.
  - The sleeper re-checks for a signal after queueing itself, with full
    barriers on both sides, so a signal arriving as it falls asleep is
    never lost.
  - Only objects that live as long as the sleeper's process are slept on
    this way.
- **Faults** raise their signals with `siginfo`. A page fault with no
  mapping gives SIGSEGV `SEGV_MAPERR`, one on a protected page
  `SEGV_ACCERR`, and an object error SIGBUS `BUS_OBJERR`; divide gives
  SIGFPE `FPE_INTDIV`, and so on. A fault that is held or ignored gets
  its default action back first.
  - An unassigned system call number posts SIGSYS, then fails with
    EINVAL (127, `invsys`, only fails).
- **Job control:** stopped processes wait until SIGCONT or SIGKILL.
  waitsys reports `CLD_STOPPED` and `CLD_CONTINUED` with `WSTOPPED` and
  `WCONTINUED`.
  - SIGCHLD follows UnixWare's two flags. Without `SA_NOCLDSTOP` the
    parent hears of stops (process 0 starts that way and fork copies it).
    SIGCHLD ignored, or `SA_NOCLDWAIT`, means no zombies, and any
    zombies already present are freed.
- **Also:** alarm and pause, sigsuspend, sigpending, sigaltstack,
  getcontext and setcontext, kill to a process, a group, or everyone,
  and `pgrpsys` (getpgrp, setpgrp, getsid, setsid, getpgid, setpgid).
  exec resets caught signals and clears both SIGCHLD flags, as in
  UnixWare.
- **Not yet:** `/proc` tracing, core files, and SIGXFSZ on EFBIG.
  (Permission to signal came with credentials, 2026-11-13; terminal job
  control and orphaned process groups on 2026-11-14.)

## LWPs (2026-11-08)

- **The model:** UnixWare's. A process holds a list of LWPs, each with
  its own id (from 1, never reused within the process), signal mask,
  pending signals, alternate stack, and FPU state; everything else is
  shared. The list and every LWP's state flags are under `p_siglock`.
- **The calls,** with UnixWare's numbers: `_lwp_create` (from a
  `ucontext_t`, with `LWP_DETACHED` and `LWP_SUSPENDED`), `_lwp_exit`,
  `_lwp_wait` (one LWP, or any undetached one with id 0), `_lwp_self`,
  `_lwp_info`, `_lwp_kill`, `_lwp_suspend`, `_lwp_continue`,
  `_lwp_sema_wait`, `_lwp_sema_trywait`, `_lwp_sema_post`, sigwait (and
  so sigtimedwait), fork1, and forkall; fork is forkall, as in UnixWare.
- **Process-wide changes** go through one of two operations:
  - `proc_single()` makes the caller the only LWP: exit and exec mark
    the others for destruction and wait until they are gone. Only one
    LWP can win; the loser of two racing calls exits itself.
  - `lwp_rendezvous()` parks every other LWP at its next return to
    user mode (or in an interruptible sleep, which it leaves with
    `ERESTART`), so that forkall copies a quiet set of user contexts.
    Suspension uses the same parking.
- **Exit:** the last LWP to exit ends the process with status 0. An
  exiting LWP becomes a zombie for `_lwp_wait` unless detached; it
  stays marked as exiting until its kthread is done with it, so a
  waiter never sees it neither live nor waitable.
- **Signals:** a signal to the process goes to an LWP waiting for it in
  sigwait, else to one that has it unmasked, else stays pending on the
  process. Faults and `_lwp_kill` go to one LWP. Stop and continue act
  on every LWP; a stop is complete, and the parent told, once all are
  parked.
- **Address spaces:** faults by several LWPs on one page keep each
  other's translation (they only change its protection), and a loser of
  a race to map a file page drops its hold; mmap without `MAP_FIXED`
  finds and maps its gap under one hold of the address space lock.
- **LWP semaphores** keep their count in user memory, changed by the
  kernel under a mutex of a bucket hashed by address space and address.
- **Not yet:** SIGWAITING and SIGLWP from the kernel (for a
  user-level thread library), bound and unbound LWPs, per-LWP
  scheduling classes and `priocntl`, a system time in `_lwp_info` (all
  of an LWP's ticks count as user time), and
  process-shared semaphores across address spaces.

## The C library (2026-11-09)

- **mlibc**, from the `belka` branch of the fork at
  `github.com/Kazuo-Kuroi/mlibc`, which starts from upstream's `v7.x`
  release branch (7.0.0) rather than `master`. Belka carries it as the
  submodule `contrib/mlibc`; the port lives in the fork, in
  `sysdeps/belka` (the system calls) and `abis/belka` (the ABI headers),
  so that it can be rebased onto later releases and offered upstream.
  It is mlibc's own code, under its MIT licence and copyright; the
  clean-room rules apply to the SVR4 and IRIX sources, not to it.
- **Language:** mlibc is C++23 and builds with meson. That stays inside
  mlibc; the kernel and Belka's own programs remain C99 and GNU make,
  which runs mlibc's build with muon (0.7 or later: earlier versions
  ignore cross files) and samurai. muon fetches mlibc's subprojects
  with git and installs every file each time, so the sysroot is
  installed afresh only when `libc.a` was rebuilt. mlibc builds with GCC
  and with Clang, each from a cross file in `tools/mlibc`, with the same
  compiler as the kernel (`TOOLCHAIN`). It needs GCC 14 or later in
  practice (C++23 explicit object parameters), though its build checks
  only for 13; `GCC_VERSION` picks a version, and a host's settings may
  go in an untracked `config.mk`. For a bare ELF target Clang does
  not predefine `_GNU_SOURCE` in C++, as it does for Linux, so the Clang
  cross file passes it.
- **Linking:** with the link-editor run directly rather than through
  the compiler driver, dynamically by default (see Shared libraries
  below). Programs link mlibc's `crt1.o` and `crti.o`, a start object,
  `libc.so` (or `libc.a`), the compiler's run-time library (libgcc, or
  compiler-rt's builtins), an end object, and `crtn.o`. With the illumos
  link-editor the start and end objects are Belka's own (`usr/lib/crt`);
  with GNU ld they are the compiler's (GCC's `crtbeginT.o`, or
  `crtbeginS.o` for a position-independent program, or compiler-rt's
  `crtbegin`). Test images get static programs stripped of debug
  information.
- **ABI headers** (`abis/belka`) give the kernel's values and layouts:
  UnixWare error numbers, signal numbers and flags, `open` flags and
  `fcntl` commands, `waitsys` options, mapping flags, and the native
  `struct stat`, `sigaction`, `siginfo_t`, `stack_t`, `ucontext_t`, and
  `utsname`. Headers for facilities Belka lacks (sockets, terminals,
  resource limits) point at mlibc's Linux ones until the kernel defines
  its own. `tools/abicheck` checks at build time that every shared
  constant, size, and offset agrees with the kernel's headers.
- **Names the kernel lacked:** `ENOTSUP` (48), `EDQUOT` (49), and
  `EOWNERDEAD` (58) take the numbers later System V releases gave them;
  `ENOTRECOVERABLE` takes 100, which UnixWare left free. Linux-only names
  that mlibc's `strerror` lists take values from 4080, which no kernel
  error uses. `SI_QUEUE`, `SI_TIMER`, `SI_ASYNCIO`, and `SI_MESGQ` take
  the later System V values, and `SI_TKILL` is `SI_LWP`. There are no
  real-time signals: `SIGRTMIN` is 35 and `SIGRTMAX` 34, an empty range.
  mlibc's thread cancellation signal is `SIGLWP`.
- **What the library does itself:** `O_CLOEXEC`, `O_DIRECTORY`, and
  `O_NOFOLLOW` (values from later System V) are carried out around
  `open`; `F_DUPFD_CLOEXEC` and the `dup` flags likewise;
  `AT_EMPTY_PATH` becomes the call on the descriptor; `readdir`
  rewrites the kernel's records, which have no `d_type`; `waitpid` runs
  over `waitsys` and builds the status word from the `siginfo_t`; every
  clock reads `gettimeofday`; `isatty` asks for `TCGETA`. System calls that fail with `ERESTART` are reissued, and
  signal handlers return through a trampoline passed with every
  `sigaction`, as the kernel expects.
- **The thread pointer** is the `%fs` base, set with `__lwp_private`, so
  `errno` and other thread-local data work from the first instruction
  of `main`.
- **Upstream fix:** mlibc 7.0.0's `recvfrom` instantiated the `Recvfrom`
  sysdep even for systems without one; the fork calls it through
  `sysdep_or_enosys` (also unfixed on `master`).
- **Tests:** `usr/tests/libctest.c`, built against mlibc, checks
  start-up and the environment, formatting and conversions, the heap,
  stdio on files, `stat`, errno, directories, `fork`, exit and signal
  statuses, `execve`, `abort`, handlers, masks and pending signals, a
  fault handled with `longjmp`, the clocks, and `uname`. The process
  self-test runs it.
- **The test programs** all build against mlibc (2026-11-13; they had a
  small C library of their own, libt, until then). `usr/tests/rawsys.h`
  gives those that test the kernel's own interfaces (LWPs and their
  semaphores and address waits, `fork1`/`forkall`, contexts, the break,
  System V `signal`, `sigwait`) inline system calls that return error
  numbers and never touch `errno`, since an LWP made with `_lwp_create`
  has no thread block of mlibc's (its `%fs` base is 0) and must not
  call into the library. The interval timers came on 2026-11-14 (see
  Interval timers below).
- **Later:** the `*at` calls, `chown`, `poll`, named FIFOs and resource
  limits came on 2026-11-12; `ppoll`, `pselect` with a mask,
  `getrusage`, and terminals with `termios` on 2026-11-13; see below.

## POSIX threads (2026-11-09)

- **Model:** one POSIX thread is one LWP (1:1). mlibc's `pthread_create`
  maps a stack (2 MB unless asked otherwise, with a guard of
  inaccessible pages below it) and starts an LWP with `_lwp_create` in a
  context giving its entry point, stack, and `%fs` base (the new TCB).
  Threads are created `LWP_DETACHED`: `pthread_join` waits on a word in
  the TCB, so the kernel need not keep exited LWPs for `_lwp_wait`.
  When the last LWP exits, the process exits with status 0.
- **Address waits** (decided 2026-11-09, native rather than UnixWare's
  user-sync calls): `_lwp_addr_wait(int32_t *addr, int32_t expected,
  const timespec *rel)` sleeps while `*addr` holds `expected`, until a
  wake, a signal (`EINTR`), or the relative timeout (`ETIMEDOUT`), and
  returns `EAGAIN` at once if the word differs. `_lwp_addr_wake(addr,
  n)` wakes up to `n` waiters (all if `n <= 0`) and returns how many.
  They take 181 and 182, which UnixWare left free. UnixWare's own calls
  (`prepblock`, `block`, `rdblock`, `unblock`, `cancelblock`, 183 to
  187) stay reserved for the i386 personality and its `libthread`:
  they keep a waiter flag the kernel writes at an address the caller
  names, and reader-writer classes, which fit mlibc's single-word
  protocol badly.
- **How they work:** waits are keyed by address space and address and
  share the LWP semaphores' hash buckets. A waiter is queued under the
  bucket's mutex from the check of its word on, so a waker, which marks
  waiters under the same mutex, either finds it queued or changed the
  word before the check; no wake is lost. Waiters sleep on the bucket's
  sync variable and go back to sleep until marked, so a wake for another
  address in the bucket costs only a recheck. Only a process's own LWPs
  share keys; process-shared waits across address spaces are not done.
- **Timeouts** are a callout that sets `l_timedout` and nudges the LWP
  as a signal would, so a timeout that fires just before the sleep is
  not missed. `lwp_timeout_start` and `lwp_timeout_stop` serve both the
  address waits and `sigtimedwait`; stopping cancels the callout (waiting
  for it if it is running) before clearing `l_timedout`. `sigtimedwait`
  used to clear it first, which a late callout could undo, leaving every
  later sleep of that LWP cut short.
- **mlibc's futexes** are these calls; `nanosleep` and the other sleeps
  are a timed address wait on a word no one wakes, with what is left
  after a signal worked out from the time of day. `pthread_kill` is
  `_lwp_kill`; thread cancellation uses `SIGLWP`.
- **Cancellation is deferred-only in effect:** no system call is marked
  cancellable yet, so a cancellation request takes effect at the next
  cancellation point (`pthread_testcancel`, joins, waits), not inside a
  blocked call, and never wherever a signal happens to land.
- **Upstream fix:** mlibc 7.0.0's `pthread_create` cleared the TCB's
  cancellation bits after the TCB was made with cancellation enabled,
  so no thread could be cancelled; the fork starts threads with it
  enabled (also unfixed on `master`).
- **Tests:** `lwptest` checks the address waits directly (a lock built
  on them under contention, wake counts, timeouts, `EAGAIN`, `EINVAL`,
  `EFAULT`, and interruption by a handler); `threadtest`, built against
  mlibc, checks creation and join, detached threads, mutexes (also timed
  and recursive), condition variables and their timeouts, semaphores,
  read-write locks, barriers, `pthread_once`, thread-specific data and
  its destructors, per-thread `errno`, `pthread_kill`, cancellation,
  `nanosleep`, and a process that exits while its threads are blocked.
- **Not yet:** cancellation inside blocked system calls, thread
  priorities and scheduling attributes (`priocntl`), CPU affinity,
  process-shared mutexes and condition variables, robust mutexes,
  freeing exited threads' stacks and TCBs (mlibc keeps them), and
  SIGWAITING for a many-to-many library.

## The link-editor (2026-11-09)

- **The illumos link-editor**, from the repository `illumos-ld`
  (carried as the submodule `contrib/illumos-ld`): `ld`, `libld`,
  `libelf`, `liblddbg`, `libconv`, and the `sgsmsg` tool, imported
  unchanged from illumos-gate `d493fab2c163` under their own paths, with
  Belka's changes as separate commits and a GNU make build for other
  hosts in `port/`. It is CDDL, with the notices kept and a "Portions
  Copyright" line in each file Belka changed; the build layer is MIT.
- **It is built for the host** with `HOSTCC` (GCC or Clang) and GNU m4,
  into `build/tools/illumos-ld`, before anything is linked. Solaris
  interfaces the sources expect come from `port/compat`: types and
  macros, Solaris threads over POSIX threads, `sysinfo` and
  `resolvepath`, and illumos's ELF headers, linked in so that they
  shadow only the host's matching ones. No Perl or Python is needed.
- **Changes to libld**, each needed by a system that illumos is not
  (static, Limine-booted, with mlibc's runtime linker):
  1. the debug stream is not initialized with `stderr`, which need not
     be a constant;
  2. TLS is allowed in static executables (illumos has none): every
     access model relaxes to local-exec, as in a dynamic executable;
  3. the `__tls_get_addr` call in a relaxed TLS sequence is dropped when
     that function is defined locally, instead of being relocated over
     the rewritten code;
  4. static executables map their ELF and program headers, so that the
     kernel can pass `AT_PHDR`;
  5. a segment with a mapfile `VADDR` keeps its mapfile `ALIGN` (Limine
     rejects alignment 0);
  6. executables' segments get physical addresses equal to their
     virtual ones (Limine loads by them);
  7. initialization and finalization arrays are ordered by priority
     (`.init_array.N`), as GNU ld does, which mlibc's start-up relies
     on.
  8. local-exec TLS offsets follow the AMD64 psABI (see Shared
     libraries below).
- **The kernel** is linked with a mapfile (`kernel.map`, beside the GNU
  `kernel.ld`). `kernel_begin.S` and `kernel_end.S`, linked first and
  last with either linker, mark the segments' bounds (`kernel_start`,
  `etext`, `erodata`, `kernel_end`); `tools/check-kernel.sh` checks after
  every link that there are three page-aligned segments, R-X, R--, and
  RW-, with physical addresses equal to virtual ones, and the symbols at
  their bounds.
- **Programs** are linked with `-dn` and `tools/ld/program.map`, which
  makes their data non-executable, between `usr/lib/crt/crtbegin.o` and
  `crtend.o`. Those mark the initialization arrays (the start labels in
  sections of priority 0, so that the priority order puts them first)
  and define `__dso_handle`, which GNU ld and the compiler's crtbegin
  would otherwise provide; compiler-rt's crtbegin also has two
  `.eh_frame` sections libld will not merge.
- **mlibc changes:** static start-up finds the program headers in the
  auxiliary vector, not through `__ehdr_start`, which only GNU ld and
  lld define (a fallback remains); GNU IFUNCs are off, since libld does
  not support them (the generic string functions are used); and GCC
  builds it with `-fno-gnu-unique`, since libld does not know the
  `STB_GNU_UNIQUE` binding.
- **Not yet:** driving the link-editor through the compiler drivers (an
  `x86_64-belka` target); C++ name demangling in its messages; and a
  native `ld` on Belka itself.

## Time, pipes, and file calls (2026-11-10)

- **The high-resolution clock:** `gethrtime()` gives nanoseconds since
  the clock started, from the invariant TSC, scaled by a 32-bit
  multiplier and shift with the product split at 32 bits so that it
  cannot overflow (plain C99, no 128-bit integers). A processor whose
  TSC is not invariant falls back to the clock tick. Processors' TSCs
  may differ slightly, so the latest value any processor read is kept
  (compare-and-swap), and no read returns an earlier one.
  `gethrestime()`, the time of day, is boot time plus `gethrtime()`, so
  it too is fine-grained. QEMU's `-cpu max` leaves the invariant TSC
  out; the test configuration asks for it (`QEMU_CPU`), and the qemu64
  model tests the fallback.
- **Clocks:** `clock_gettime` (210) and `clock_getres` (211), with the
  POSIX clock numbers the C library uses: the time of day, monotonic
  time (the raw, coarse, and boot-time ones are the same clock), and
  the process's and the LWP's processor time. Resolution is 1 ns from
  the TSC, else a tick; processor time is counted in ticks.
- **Processor time:** a process's is its exited LWPs' ticks (`p_ticks`,
  added as each exits) plus its live LWPs'; a reaped child's total is
  added to its parent's `p_cticks`. `times` (UnixWare's 43) reports
  them in ticks, all as user time for now, and returns the ticks since
  boot; the C library's `sysconf(_SC_CLK_TCK)` is `HZ` (100).
- **Timeouts** are rounded up to ticks and one tick added, since a
  callout set for n ticks runs at the n-th tick boundary, which can be
  most of a tick sooner; the nanosecond clock showed `nanosleep`
  returning early.
- **`sched_yield`** (212) lets other threads of the same priority run.
- **Pipes** (`pipe`, UnixWare's 42, returning the two descriptors in
  `%rax` and `%rdx`): one private `VFIFO` vnode (`sys/fs/fifofs`), opened
  for reading on the first descriptor and for writing on the second
  (POSIX pipes, not System V's two-way STREAMS ones). Its data is a
  16 KB ring buffer; writes of up to `PIPE_BUF` (4096) bytes are atomic;
  reading with no writer left is end of file; writing with no reader
  sends `SIGPIPE` to the writing LWP and fails with `EPIPE`.
  `O_NONBLOCK` makes a call that would wait fail with `EAGAIN`, and
  `O_NDELAY` return 0, as in System V. Seeking on a pipe fails with
  `ESPIPE`. Named FIFOs share the node (below).
- **File calls with UnixWare's numbers:** `fsync` (58), `fchmod` (93),
  and `readv` and `writev` (121, 122; at most 1024 vectors). The C
  library also gained `chmod`.
- **`getcwd`** is the C library's, walking up through `..` as System V's
  does: each parent's entry with the child's device and inode names it,
  and across a mount point every entry is examined, since a directory's
  inode numbers are not those of what is mounted on it.
- **A signal-return race fixed:** `setcontext` copied the new
  floating-point state into the LWP's save area before disabling
  interrupts, so a switch away in between saved the handler's live
  registers over it. It now copies and loads with interrupts off.

## Shared libraries (2026-11-10)

- **Exec and the program interpreter:** a program may name an
  interpreter (`PT_INTERP`, a path of at most `MAXPATHLEN`). Exec maps it
  at `VM_INTERP_BASE` and starts there, with `AT_BASE` its load address
  and `AT_ENTRY` the program's entry. The interpreter must be executable,
  `ET_DYN`, and name no interpreter of its own. A position-independent
  program (`ET_DYN`) is loaded at `VM_PIE_BASE`.
- **The shared C library** is mlibc built a second time, as its runtime
  linker and C library, in `build/mlibc-shared-$(TOOLCHAIN)`.
  - The illumos link-editor links both, whatever `LINKER` says.
  - mlibc links through the compiler driver with GNU ld's options, so
    the cross file (`tools/mlibc/*-shared.cross`) names
    `tools/ld/illumos-cc` as the compiler. It compiles with the real
    compiler and links with the illumos options (`-G`, `-h`, `-R`,
    `-z defs`, `-z allextract`, `-z rescan-start`, and so on).
  - A GNU version script becomes a mapfile, its patterns expanded
    against the symbols the objects define, since mapfiles have no
    wildcards. That is how `libc.so` hides its C++ symbols.
  - Asked which linker it is (meson's `cc -Wl,-v`), the wrapper says it
    takes GNU ld's options.
  - The C library takes its runtime helpers from libgcc or compiler-rt.
- **Names and places** (decided 2026-11-10): SVR4's versioned names in
  `/usr/lib64`. The runtime linker is `/usr/lib64/ld.so.1`, which every
  dynamic program names as its interpreter; the C library is
  `libc.so.1`, with `libc.so` for the link-editor. mlibc's fork gained a
  `soversion` option for this, and its search path is `/usr/lib64`.
  `libc.a` and the start-up objects live there too.
- **The sysroot** holds both builds: the static one installed first,
  the shared one over it. A build is configured afresh when its options
  or its cross file change; the cross files are made from
  `tools/mlibc/*.cross` with the toolchain's `CC` and `CXX` filled in.
- **Programs built against mlibc are dynamic by default.** `libctest`,
  `threadtest` and `dyntest` are dynamic; `libctest-static` is
  `libctest` linked statically, so the static start-up stays tested.
  - The link-editor finds a shared object's own dependencies
    (`libc.so.1` needs `ld.so.1`) in the sysroot: illumos ld's `-Y P`
    makes it the default directory, GNU ld's `-rpath-link` the same.
    The installed `libc.so.1` has no run path of its own.
- **The test images** (12 MB) carry `ld.so.1` and `libc.so.1` in
  `/usr/lib64`, and the process self-test links the root's `/usr/lib64`
  to the image's, so programs use their real interpreter path.
  - The copies are linked a second time with the link-editor's `-s`,
    not stripped. GNU strip rewrites the illumos link-editor's dynamic
    objects wrongly: it moved `ld.so`'s data segment and emptied a
    program's `PT_INTERP`.
  - Dynamic programs are copied unstripped.
- **`AT_EXECFN`** (31, the number the C library's headers use): exec
  copies the program's path, as it was given, onto the new stack. The
  runtime linker expands `$ORIGIN` in the program's own run path from it.
- **Mapped objects:** the runtime linker reserves an object's range
  with an inaccessible anonymous mapping, at an address the kernel
  chooses, and maps each segment from the file over it with
  `MAP_FIXED`, private and copy-on-write, so text is the page cache's.
  It no longer reads objects into anonymous memory at fixed addresses.
- **mlibc changes**, for the illumos link-editor's output:
  - OS-specific dynamic tags, and those of the value range such as
    `DT_CHECKSUM`, are ignored, in `ld.so`'s check of itself too.
  - `DF_ORIGIN` and `DF_1_ORIGIN` are accepted.
  - The `PT_SUNW_UNWIND` (older illumos output) and `PT_SUNWSTACK`
    segments are ignored.
  - A relocation against a local symbol uses that symbol in its own
    object, with no lookup. libld gives TLS module relocations the TLS
    section's symbol, where GNU ld uses symbol 0.
  - `ld.so` finds its own ELF header at its base address when
    `__ehdr_start` is undefined.
- **libld changes:**
  - An executable's local-exec TLS offsets are its TLS size rounded to
    the segment's own alignment. That is the AMD64 psABI rule, which GNU
    ld and mlibc's runtime linker follow. libld rounded to 16 bytes, as
    Solaris's runtime linker expects. Static programs had matched only
    because their TLS size was a multiple of 16.
  - The `.eh_frame_hdr` segment is `PT_SUNW_EH_FRAME`, the value the
    AMD64 psABI requires (`PT_GNU_EH_FRAME`), which unwinders other than
    illumos's look for, rather than the older `PT_SUNW_UNWIND`.
  - **Position-independent executables** (`-z type=pie`, after Oracle
    Solaris's option; illumos has none). One is a shared object that
    names an interpreter (the default one if `-I` is not given), marked
    `DF_1_PIE`. Its own references bind to its own definitions, as with
    `-B symbolic`, since nothing can interpose on a program's symbols;
    like an executable it may leave nothing undefined, and its TLS is
    the first static block, so the executable's TLS models and
    relaxations apply. It asserts `-z text`, and takes no soname.
  - It makes no copy relocations, so position-independent code must
    reach other objects' data through the GOT: clang's does, and GCC
    needs `-mno-direct-extern-access` (`LIBC_PIE_CFLAGS`).
- **Tests:** `usr/tests/dyntest.c` checks:
  - that the interpreter ran, and `AT_EXECFN`;
  - calls and data into `libc.so.1`: stdio, the heap, errno, and the
    environment;
  - `libdt.so.1` (`usr/tests/libdt.c`, a library of the tests' own, in
    the images' `/lib`), found through the run path `$ORIGIN/../lib`:
    its functions, its data (which the program copies into its own),
    its constructor, and calls from it into `libc.so.1`;
  - the program's, libc's and libdt's TLS across threads;
  - `dlopen` and `dlsym`, of `libc.so.1` and `libdt.so.1`;
  - `fork`, constructors, and exit handlers.

  `dyntest-pie` is the same program, position-independent, loaded at
  `VM_PIE_BASE`. With `LINKER=gnu`, GNU ld links them, and `libdt.so.1`,
  against the same `libc.so.1`.
- **Not yet:** shared libraries of Belka's own beyond the test one,
  `libc.so.1`'s versioning of its symbols (mapfile versions), lazy
  and lazy binding (mlibc binds everything at load). Set-ID programs
  get `AT_SECURE`, and mlibc's dynamic linker then ignores
  `LD_LIBRARY_PATH` and `LD_PRELOAD` (2026-11-13).

## Named FIFOs (2026-11-12)

- **Making one:** `mknod` (UnixWare's 14) with `S_IFIFO` in the mode;
  other types fail with `EINVAL` until there are device files. tmpfs and
  ext2 create FIFO nodes (`EXT2_FT_FIFO` in the directory entry). The C
  library's `mkfifo` is `mknod`, as in System V.
- **Opening one:** the file system's `VFIFO` vnode holds only the name
  and attributes. `vn_open` checks access on it, then trades it for a
  fifofs node with `fifo_vp()`: one node per file system vnode while
  any process has the FIFO open (a list under a spin lock), holding the
  file system's vnode. The node is a pipe's, so reading and writing,
  `PIPE_BUF` atomicity, `SIGPIPE` and the non-blocking behaviour are
  the same; attributes, `chmod` and access checks go to the file
  system's vnode, and `st_size` is the bytes held.
- **Open semantics (POSIX):** a reader waits for a writer, and a writer
  for a reader; each waits until the other side is open or has been
  opened since it began waiting. With `O_NONBLOCK` or `O_NDELAY` a
  reader goes ahead, and a writer with no reader fails with `ENXIO`.
  Opening for both never waits. An interrupted open undoes its count.
- **Data** is discarded once neither end is open; the node goes with
  the last reference.

## Owners (2026-11-12)

- **`chown` (16), `fchown` (94) and `lchown` (130)**, UnixWare's
  numbers, set a file's owner and group through `VOP_SETATTR`; an id of
  `(uid_t)-1` keeps that one. ext2 stores ids past 16 bits in the high
  halves. Who may change an owner, and the set-ID bits it clears, came
  with credentials (2026-11-13). The C library's `Fchownat` maps onto
  the three calls.

## poll (2026-11-12)

- **`poll`** (UnixWare's 87) with System V's event bits, which mlibc's
  Belka ABI now carries too (`POLLWRNORM` is `POLLOUT`, `POLLWRBAND`
  0x100). `VOP_POLL(vp, events, &revents, &head, cr)` reports which
  events hold now and hands back the object's `struct pollhead`; files,
  directories and the console are always ready (`fs_poll`).
- **No lost wakeups:** a pass that finds nothing registers the caller on
  every head, then looks once more; anything after the registration
  comes through `pollwakeup()`, which marks each registered poller fired
  and wakes it. The poller's state is on its stack, reachable only from
  the heads, and it unregisters before returning; its files stay held,
  so no head goes away under it. Locks: `ph_lock`, then `ps_lock`.
- **Results:** a descriptor open one way sees only that way's events;
  `POLLERR`, `POLLHUP` and `POLLNVAL` come unasked. Pipes and FIFOs are
  readable with data, hung up with no writer (a named FIFO once a writer
  has come and gone), writable with room for `PIPE_BUF` bytes, and in
  error with no reader. A signal ends the wait with `EINTR`, never a
  restart, as POSIX asks; the timeout is milliseconds, rounded up to
  ticks plus one.
- **`select`** is the C library's, on `poll`: readable is `POLLIN` or a
  hang-up or error, writable `POLLOUT` or an error, exceptional
  `POLLPRI`. It now goes through `pollsys` (2026-11-13, below).

## Resource limits (2026-11-12)

- **`getrlimit` (129) and `setrlimit` (128)**, UnixWare's numbers, with
  System V's resources: CPU 0, FSIZE 1, DATA 2, STACK 3, CORE 4, NOFILE
  5, VMEM 6 (`RLIMIT_AS`). Limits are 64-bit and `RLIM_INFINITY` is all
  ones, as mlibc has it; mlibc's Belka ABI gained `resource.h` with these
  numbers. A soft limit above its hard one is `EINVAL`; only the
  superuser may raise a hard limit (`EPERM`). fork copies the limits.
- **Defaults:** everything unlimited but the stack (soft 8 MB, the
  space set aside for it) and open files (1024, `NOFILE_MAX`, which also
  caps whatever is set).
- **Enforcement:**
  - NOFILE: no descriptor at or above the soft limit: `EMFILE` when none
    is free, `EINVAL` for `F_DUPFD`, `EBADF` for `dup2`.
  - FSIZE: System V's idea of a write limit in the `uio` (`uio_limit`):
    tmpfs and ext2 stop a write there, a write that can do nothing
    fails with `EFBIG` and sends `SIGXFSZ` to the writing LWP, and so
    does `ftruncate` past it.
  - DATA: the break may not grow past it.
  - VMEM: `mmap` and the break may not take the mapped total past it
    (`as_size()`, the sum of the segments; a `MAP_FIXED` mapping over
    existing ones is counted in full).
  - STACK: exec maps the soft limit, kept between 1 MB (room for the
    arguments, so exec never fails after the old image is gone) and
    `VM_STACK_SIZE`.
  - CPU: `userret()` compares `lbolt` with the process's next check
    time, set only while a limit is finite, and about once a second
    then sums the process's ticks: `SIGXCPU` past the soft limit (each
    second), `SIGKILL` past the hard one.
  - CORE is kept for when there are core files.

## The *at calls (2026-11-12)

- **Calls:** UnixWare 2 has none, so they are Belka's own, numbered
  after `yield`: `openat` 213, `mknodat` 214, `mkdirat` 215, `unlinkat`
  216, `renameat` 217, `linkat` 218, `symlinkat` 219, `readlinkat` 220,
  `fstatat` 221, `fchownat` 222, `fchmodat` 223, `faccessat` 224. Each
  takes its arguments in the POSIX order.
- **Flags** (`<sys/fcntl.h>`) take the values later System V gave them:
  `AT_REMOVEDIR` 0x1, `AT_SYMLINK_FOLLOW` 0x2, `AT_EACCESS` 0x4,
  `AT_SYMLINK_NOFOLLOW` 0x1000. `AT_FDCWD` is -100, the value mlibc's
  Belka ABI already had. A flag a call does not take is `EINVAL`.
- **Lookup:** a relative path starts at the directory open on the
  descriptor, held for the call; `lookuppn()` always had a start
  directory. An absolute path ignores the descriptor, and `AT_FDCWD`
  means the current directory. A descriptor that is not open is
  `EBADF`, and one that is not a directory `ENOTDIR`. Search permission
  on it is checked as on any directory of a path.
- **Kernel interface:** the path functions in `vfs_vnops.c` became
  their *at forms (`vn_openat`, `vn_removeat`, `vn_linkat` with a follow
  flag, and so on); the plain names are inline wrappers that pass NULL,
  the current directory. The old system calls are the new ones with
  `AT_FDCWD`.
- **Details:** `linkat` follows a last link in the existing path only
  with `AT_SYMLINK_FOLLOW`, as `link` never does. `fchmodat` with
  `AT_SYMLINK_NOFOLLOW` fails with `EOPNOTSUPP` on a link, which has no
  mode of its own, and changes anything else. `faccessat` with
  `AT_EACCESS` checks with the effective ids rather than the real ones.
- **C library:** every `*at` sysdep calls the kernel; `open`, `stat`
  and `readlink` go through the *at calls. mlibc declares `renameat`
  only for POSIX 2008, which `_DEFAULT_SOURCE` does not imply there.

## pollsys and getrusage (2026-11-13)

- **`pollsys(fds, nfds, timeout, mask)`** (225, Belka's own, after the
  Solaris call of that name) is `poll` with a `struct timespec` timeout
  (NULL: none) and a signal mask held for the wait alone (NULL: the
  mask stays). The mask goes in as `sigsuspend` puts its own: the old
  one is kept in `l_sigoldmask`. A wait that a signal ends (`EINTR`)
  leaves the old mask to the signal's delivery, which restores it after
  the handler, so the signal is taken under the wait's mask and no
  other slips in between. A wait that ends any other way puts the old
  mask back before returning. The timeout is ticks as for the other
  timed waits: rounded up, plus one.
- **The C library:** `ppoll` is `pollsys`, and `select` and `pselect`
  build their `pollfd` array and call it with the timeout and mask as
  given. mlibc declares `ppoll` only for POSIX 2024 or `_GNU_SOURCE`.
- **`getrusage(who, struct rusage *)`** (226, Belka's own; UnixWare 2
  has none) for `RUSAGE_SELF` and `RUSAGE_CHILDREN` (the children
  reaped). Only the times are kept, and all processor time counts as
  user time, as it does for `times`; the other fields are zero. The
  kernel's `struct rusage` has mlibc's layout.

## Credentials (2026-11-13)

- **`struct cred`** (SVR4): real, effective, and saved user and group
  ids and up to `NGROUPS_MAX` (16, as in UnixWare) supplementary groups,
  reference counted and never changed once shared; a change makes a
  copy (`crdup`) and installs it. Privilege is an effective user id of
  0; there is no finer privilege model yet.
- **Where they live:** the process's `p_cred` is replaced only by the
  process itself, under `p_lock`, with the pointer swapped under a
  small spin lock, `p_crlock`, so `kill` can take a reference to
  another process's credentials. Each LWP keeps its own reference,
  `l_cred`, brought up to date on entry to every system call (UnixWare
  does the same), so one call sees one set throughout and needs no lock:
  `CRED()`. An open file keeps the credentials it was opened with
  (`f_cred`); kernel threads use `kcred`.
- **Calls,** with UnixWare's numbers: `setuid` 23, `setgid` 46,
  `setgroups` 91, `getgroups` 92, `setegid` 136, `seteuid` 141;
  `getuid` and `getgid` return the real id and the effective one in the
  second register. POSIX rules with saved ids: the superuser's
  `setuid` sets all three, `seteuid` the effective one only; anyone
  else may set the effective id to the real or saved one. Ids above
  `0x7fffffff` are `EINVAL`. `setreuid` and the `setres*` calls are
  not provided.
- **File permissions:** the file systems check a file's own bits with
  `vaccess()` (owner, then group including supplementary groups, then
  others; the superuser may do anything but execute a file no one may
  execute). The rest is common, in `vfs_vnops.c` and `lookuppn()`:
  search permission on every directory of a path, checked before the
  name cache; write and search permission on a directory to make or
  remove a name; sticky directories (only the file's or directory's
  owner, or the superuser, may remove or rename a name: `EPERM`); and
  write permission on a directory moved to another parent.
- **New files** belong to the effective user and group, or to the
  directory's group if it is set-group-ID, in which case a new
  directory inherits the bit. A file `open` has just made is not
  checked against its own mode (so `O_CREAT|O_RDWR` with 0444 works);
  `open` always creates exclusively underneath, so a file someone else
  made meanwhile is checked as usual.
- **Changing attributes:** only the owner or the superuser may
  `chmod`; anyone else loses `S_ISVTX` on a file that is not a
  directory and `S_ISGID` for a group it is not in. `chown` follows
  `_POSIX_CHOWN_RESTRICTED`: the owner may change the group to one of
  its own, nothing more, and a change by anyone but the superuser
  clears the set-ID bits. A write by anyone but the superuser clears
  them too (System V).
- **`access` and `faccessat`** check with a copy of the credentials
  whose effective ids are the real ones, put in `l_cred` for the call,
  so the path's directories are searched as the real user too;
  `AT_EACCESS` uses the effective ids.
- **Set-ID programs:** exec gives the effective user or group of the
  file's owner or group for `S_ISUID` or `S_ISGID`, and then sets the
  saved ids to the effective ones. When the effective ids differ from
  the real ones the auxiliary vector carries `AT_SECURE` 1 (number 23,
  the C library's), and mlibc's dynamic linker ignores
  `LD_LIBRARY_PATH` and `LD_PRELOAD`.
- **Signals and limits:** a signal may be sent by the superuser, or by
  a process whose real or effective user id is the target's real or
  saved one, and `SIGCONT` to any process in the same session.
  `kill` to a group fails with `EPERM` if processes matched but none
  could be signalled. Only the superuser raises a hard resource limit.
- **The C library:** mlibc's `setuid`, `seteuid`, `setgid`,
  `setegid`, `getgroups`, and `setgroups` call the kernel. `truncate`
  is `open` for writing (which checks permission) and `ftruncate`.
- **Tests:** `credtest` (mlibc) starts as the superuser, sets files up
  on ext2, and checks each rule as user 100 in child processes,
  including a set-ID copy of itself that checks its ids and
  `AT_SECURE`. The process self-test now also counts `cred` among the
  zones that must not leak.
- **Not yet:** a login, `/etc/passwd`, and an init that drops
  privilege, so everything else still runs as the superuser; mount
  options (`nosuid`); `setreuid`; privileges finer than uid 0.

## Terminals (2026-11-13)

- **ABI:** System V's `termios` (four 32-bit mode words, as UnixWare's
  `tcflag_t` was 32 bits, and `NCCS` 19 control characters) and the
  older `termio` (16-bit words, a line byte, `NCC` 8), with System V's
  flag values, `c_cc` indexes (`VMIN` and `VTIME` share slots 4 and 5
  with `VEOF` and `VEOL`), and speeds (`CBAUD` 017, up to `B38400`).
  ioctls: `TCGETA`/`TCSETA`/`W`/`F`, `TCGETS`/`TCSETS`/`W`/`F`,
  `TCSBRK`, `TCXONC`, `TCFLSH`, `TIOCGWINSZ`/`TIOCSWINSZ`,
  `TIOCGPGRP`/`TIOCSPGRP`, `TIOCGSID`, `TIOCSTI`, and for any file
  `FIONBIO`, `FIOCLEX`, `FIONCLEX` (handled in `ioctl` itself) and
  `FIONREAD`. `TIOCSCTTY`, which UnixWare lacks, takes Solaris's
  number, `tIOC|132`. `tools/abicheck` checks all of them against
  mlibc's.
- **ioctl** reaches a vnode through a new, last `vop_ioctl`; file
  systems leave it NULL, which is `ENOTTY`.
- **Line discipline** (`kern/tty.c`, Belka's own): `c_iflag` input
  mapping and `IXON`/`IXANY`; `ISIG` sends `SIGINT`, `SIGQUIT`, or
  `SIGTSTP` to the foreground group and flushes input unless `NOFLSH`;
  canonical lines with `VERASE`, `VKILL`, and with `IEXTEN` `VWERASE`
  and `VLNEXT`, a read returning at most one line, `VEOF` ending a line
  unread (an empty one reads as end of file); otherwise `VMIN` and
  `VTIME` in the four POSIX combinations (`VTIME` from the read with
  `VMIN` 0, else from each character). Echo with `ECHOE`, `ECHOK`,
  `ECHOKE`, `ECHONL`, `ECHOCTL`; output with `OPOST`, `ONLCR`, `OCRNL`,
  `ONOCR`, `OLCUC`, and stopping. Modes leaving canonical mode pass on a
  half-edited line. `O_NONBLOCK` reads and writes give `EAGAIN`,
  `O_NDELAY` reads 0.
- **The console** is a terminal: its vnode routes read, write, ioctl
  and poll to it, output goes out raw under printf's lock (`cnwrite`),
  and the 16550 now takes input by interrupt (ISA IRQ 4, enabled in
  `configure()`) into it. Kernel messages still go to the device
  directly. Defaults: `ICRNL IXON IMAXBEL`, `OPOST ONLCR`, `CS8 CREAD`
  at `B38400`, `ISIG ICANON ECHO ECHOE ECHOK ECHOKE ECHOCTL IEXTEN`,
  and the usual control characters (`^C`, `^\`, DEL, `^U`, `^D`, `^Z`,
  `^S`/`^Q`, `^W`, `^V`), 24 by 80.
- **The C library:** Belka's ABI has its own `termios.h` and
  `ioctls.h`; mlibc's generic `termios.h` and `sys/ioctl.h` now define
  Linux's ioctl numbers only when the ABI has not. `tcgetattr`,
  `tcsetattr` (`TCSANOW`, `TCSADRAIN`, `TCSAFLUSH` pick the `TCSETS`
  form), `tcflush`, `tcdrain`, `tcflow`, `tcsendbreak` and the window
  size calls are the ioctls; `isatty` asks for `TCGETA`.
- **Tests:** `ttytest` (mlibc) types on the console with `TIOCSTI`, echo
  off, and checks lines and editing, end of file, the four `VMIN`/`VTIME`
  cases, `O_NONBLOCK`, the signal characters and `NOFLSH`, `SIGWINCH`,
  stopped output, `TCGETA`/`TCSETA`, and flushing. Serial input through
  the interrupt was checked by hand, feeding characters to QEMU's serial
  port; the automatic tests' serial port is a file, with no input.
- **Not yet:** fill and delay characters, and `VDISCARD`, `VREPRINT` and
  `VDSUSP`. (Job control and pseudo-terminals came on 2026-11-14,
  below.)

## Job control and pseudo-terminals (2026-11-14)

- **Controlling terminal:** a session leader with none that opens a
  terminal belonging to no session, without `O_NOCTTY`, makes it its
  own with its group in the foreground (SVR4), or takes it with
  `TIOCSCTTY`. The terminal records its session and foreground group
  (`t_sid`, `t_pgrp`); a list of every terminal finds a session's. The
  kernel's own session (0) never has one, so the processes the kernel
  starts are not subject to job control.
- **Background access** (POSIX): a read by a process of a background
  group of the terminal's session sends `SIGTTIN` to its group, and a
  write with `TOSTOP`, or `tcsetattr`, `tcflush`, `tcflow`, `tcdrain`,
  `tcsendbreak` and `tcsetpgrp`, sends `SIGTTOU`. The call then ends
  with `ERESTART`, so it is made again once the group continues (or
  `EINTR` for a handler without `SA_RESTART`). An orphaned group gets
  `EIO` instead, as does a read with `SIGTTIN` held or ignored; a write
  with `SIGTTOU` held or ignored goes on. `VSUSP` does not stop an
  orphaned group.
- **SIGHUP:** when a session leader exits, its terminal's foreground
  group gets `SIGHUP` and `SIGCONT` and the session loses the terminal.
  A hang-up (a pseudo-terminal's master closed) does the same for the
  foreground group and the leader's group, and from then on reads see
  end of file and writes fail with `EIO`.
- **Orphaned process groups** (POSIX): an exit that orphans a group
  with a stopped member, its own group or a child's (up to 32 distinct
  groups checked per exit), sends each member `SIGHUP` and `SIGCONT`.
  A group is orphaned when no live member has a parent in another group
  of the same session; process 0 is in session 0, so a group of another
  session whose members' parents are gone is orphaned.
- **ioctl numbers** for pseudo-terminals are System V's: `ISPTM`
  (`('P'<<8)|1`) and `UNLKPT` (`('P'<<8)|2`).
- **devfs**, mounted on `/dev` (once; until there are device files on
  disk): `console`, `null`, `zero`, `tty` (the caller's controlling
  terminal, opened in its own right; `ENXIO` if none), `ptmx`, and
  `pts/N`. Device numbers (`<sys/mkdev.h>`, System V's names) put the
  major in the high 32 bits; the majors are Belka's. Device vnodes share
  `spec_*` operations, with their owner and mode in a `struct specattr`.
  `vn_openat` lets `VOP_OPEN` put another vnode in its place, which
  `ptmx` and `tty` do.
- **Pseudo-terminals** (`kern/tty_pty.c`), after System V's ptm and pts
  (up to 64): opening `ptmx` makes a pair and opens its master; the
  slave, a full terminal with the line discipline, may be opened once
  `UNLKPT` was given, and belongs to the real user and group that opened
  the master, mode 0620, so `grantpt` has nothing to do. The slave's
  output goes into a 4 KB buffer the master reads (a full one makes the
  slave's writes wait, `t_outspace`); what the master writes is the
  slave's input, waiting for room. Closing the last master file hangs
  the slave up; with every slave file closed, the master reads end of
  file. ioctls on the master other than `ISPTM`, `UNLKPT` and
  `FIONREAD` are the slave terminal's (modes, window size). A pair goes
  when neither vnode is referenced, and its name leaves the name cache.
- **The C library:** `posix_openpt` opens `/dev/ptmx`; `unlockpt` is
  `UNLKPT`; `ptsname` checks `ISPTM` and makes `/dev/pts/N` from the
  master's minor number.
- **Tests:** `ptytest` (mlibc) checks devfs, a pair both ways with echo,
  raw mode and the window size, end of file on either side, a session
  leader taking its controlling terminal on open, `/dev/tty`, `SIGTTIN`,
  `SIGTTOU` with `TOSTOP`, `EIO` with `SIGTTIN` ignored, `^C` through
  the master, `SIGHUP` on hang-up and on the leader's exit, and `SIGHUP`
  with `SIGCONT` for an orphaned group with a stopped member. With the
  stop signals disabled in the kernel it fails, as it should.
- **Not yet:** `SIGHUP` on a real line's carrier loss (no modem
  control), packet mode, BSD-style `/dev/ptyXX`, and an init and login
  that set up sessions on terminals.

## Processor time (2026-11-14)

- **Sampled at the clock tick,** in the System V manner: each tick is
  charged to the thread it interrupts, as user time if the interrupted
  code was in user mode (`%cs` at privilege 3) and as system time
  otherwise, interrupt handling included. A thread keeps `kt_ticks` and
  `kt_uticks`; a process keeps the same for its exited LWPs and for its
  reaped children. The resolution is the tick (10 ms); precise
  accounting at kernel entry and exit was not needed yet.
- **Reported by** `times`, `getrusage`, `_lwp_info`, and, for an exited
  child, the `si_utime` and `si_stime` of the `SIGCHLD` and `waitsys`
  `siginfo_t` (clock ticks; the child's own time with that of the
  children it reaped). The C library's `wait3` and `wait4` fill
  `ru_utime` and `ru_stime` from there; the other `rusage` fields are
  zero. Stopped and continued children report no time.
- **The CPU limit and the CPU-time clocks** count user and system time
  together.
- **Tests:** `libctest` spins (user time) and copies from `/dev/zero`
  (system time), and checks each lands on its side in `times`,
  `getrusage` and `wait4`. Counting every tick as user time makes it
  fail.

## Interval timers (2026-11-14)

- **`setitimer` and `getitimer`** are UnixWare's 169 and 170; `alarm`
  (27) is the real timer without an interval. Each process has three,
  in clock ticks (`kern_itimer.c`): `ITIMER_REAL`, a callout, sends
  `SIGALRM`; `ITIMER_VIRTUAL` counts down at each tick taken in user
  mode (`SIGVTALRM`), `ITIMER_PROF` at every tick of the process's
  (`SIGPROF`), both from `sched_tick` on any processor by
  compare-and-swap. An expired timer with an interval is reloaded.
- **The real timer's state** is under `p_siglock`, which its callout
  takes: cancelling clears `p_alarm` first, so a callout already on its
  way does nothing, and `untimeout` waits for one that is running. Its
  callout is set a tick past the expiry recorded, since a callout runs
  at a tick boundary that may come at once; the time left reads as
  asked, and never less than that passes.
- **Not inherited** by `fork`; kept across `exec`; the real one is
  cancelled at exit. mlibc's `setitimer`, `getitimer` and `alarm` are
  the calls themselves.
- **Tests:** `libctest`'s `test_itimers`: a repeating real timer, alarm
  sharing it, the virtual timer ignoring sleep and system time, the
  profiling timer counting system time, old values, and a child without
  timers. Counting system time against the virtual timer makes it fail.

## Init (decided and built 2026-11-14)

- **BSD-style init and rc,** not System V's `inittab` and run levels:
  NetBSD's `init` (`contrib/netbsd`, BSD licences kept with the code),
  `/etc/rc` with `/etc/rc.conf` over `/etc/defaults/rc.conf`, single
  user and multi user only. The rc is Belka's own and minimal for now:
  no `rc.d` or `rcorder` until there are utilities and services for
  them; site additions go in `/etc/rc.local`.
- **The boot:** without `selftest` on the command line (the test ISOs
  have it), the kernel mounts the ext2 root from `root=vdN` (`vd0` by
  default), devfs on `/dev`, and runs `/sbin/init` (or `init=path`;
  `single` passes `-s`) as process 1. Init starts in process 0's session
  and makes its own with `setsid`; it never gets a controlling terminal
  (`tty_open`). If it exits, the kernel panics.
- **Orphans go to init** (`initproc`), which hears of zombies among
  them by `SIGCHLD`; until init runs, and in a self-test boot, process 0
  reaps them as before. `kill(-1, sig)` leaves init alone, as System V
  does (the caller is still included).
- **`uadmin`** (UnixWare's 55, `kern_uadmin.c`), for the superuser:
  `A_REBOOT` stops at once; `A_SHUTDOWN` sends `SIGKILL` to every other
  process but init, waits up to five seconds, writes back every file
  system with `vfs_shutting_down` set, so ext2 also marks itself clean
  as an unmount would, and then halts or reboots. Belka's
  `reboot`/`halt` first stop init's logins (`SIGTSTP`), send `SIGTERM`
  to all, wait two seconds and `sync`.
- **Logins:** init runs getty on each line `/etc/ttys` turns on. getty
  is Belka's own and small (no `gettytab`): it takes the line as its
  controlling terminal, sets sane modes, and runs NetBSD's `login`
  (set-user-ID root), which checks the password with `crypt` and drops
  to the user's IDs. Root may log in only on a line marked `secure`.
  The password file is `/etc/passwd` itself for now (mlibc reads no
  shadow file), with NetBSD's `$sha1$` hashes: bcrypt is left out for
  its advertising clause. The image's root has no password.
- **The shell** is mksh R59c (`contrib/mksh`), `/bin/sh`, built without
  its `Build.sh`: a hand-written configuration and our own generators
  for its option tables and signal names.
- **The compat library** (`usr/lib/compat`, MIT) gives the imported
  programs the BSD interfaces mlibc lacks: `<sys/cdefs.h>` macros, an
  in-memory `dbopen` for init's session table, `getttyent`, `fparseln`,
  `strvis`, `crypt`, `getprogname`, `strtonum`, `sysctl` for
  `hw.machine`. Some are stand-ins: `setlogin` and `revoke` do nothing
  (the kernel keeps no login name and cannot revoke a terminal yet),
  utmp and wtmp are not kept, and `arc4random` is not for secrets.
- **mlibc fixes found on the way:** `login_tty` closed its descriptor
  even when it was 0 to 2; reading a line-buffered or unbuffered stream
  now flushes line-buffered output first, so a `printf` prompt shows
  before `getchar` waits; `strsignal` knows `SIGEMT`, `SIGWAITING`,
  `SIGLWP` and `SIGAIO`; the Belka ABI's `NSIG_MAX` is 35, not Linux's
  1024; and `socket` fails with `EAFNOSUPPORT`, which keeps `syslog`
  quiet.
- **Images and tests:** `tools/mkroot.sh` builds the root image with
  `fakeroot` (root-owned files, set-user-ID `login`). `make run` boots
  it to a login prompt on the serial console; `make run-selftest` is the
  old self-test boot. `make test-boot` boots the test image, whose
  `/etc/rc.local` runs `usr/tests/boottest` in the background: it checks
  root under init with devfs, an orphan going to init, and on a
  pseudo-terminal a wrong password turned away, root refused on a line
  not marked secure, and the test user logged in to a shell with the
  user's IDs, home and name; then it halts. The run must show that and
  the console's getty, and the image must pass `e2fsck` afterwards.
- **Not yet:** `rc.d`, a shadow password file, utmp, `revoke`,
  `setlogin`, setting the host name. (The utilities came the same day;
  see below.)

## Utilities (2026-11-14)

- **ksenon-utils,** the Ksenon system's own 45 System V-style
  utilities (C99, POSIX-2001/XSI, MIT), are `/bin`'s (superseded: `/usr/bin`; see
  [The file system hierarchy](#the-file-system-hierarchy-2026-11-23)): the
  `contrib/ksenon-utils` submodule, on that repository's `belka` branch,
  which adds `lib/plat_belka.c` (the mount table and device numbers).
  They build with their own strict flags and their own `libxn`, against
  mlibc alone, not the compat library. As their own Makefile does, all
  but `mv` (and so `cp` and `ln`) are linked dynamically against
  `libc.so.1`; `mv` is static, so that it runs while the libraries are
  being moved. Their suite needs `grep`, `sed` and `awk`, so it runs on
  GNU/Linux; on Belka, `usr/tests/utiltest.sh` (only the utilities and
  the shell) runs from the boot test.
- **Calls they brought:** `statvfs` and `fstatvfs` (UnixWare's 103 and
  104; `<sys/statvfs.h>`, System V's struct with `f_basetype`, its
  fields 64 bits wide), `utime` (30) and `utimensat` (Belka's 227:
  nanoseconds, `UTIME_NOW`, `UTIME_OMIT`, `AT_SYMLINK_NOFOLLOW`; the
  owner or the superuser sets any times, anyone who may write sets them
  to now), `nice` (34) and `stime` (25).
- **Nice values** are System V's, 0 to 39 with `NZERO` 20, per process
  and inherited by `fork`. A process's LWPs share one time-share job,
  whose weight index is 40 less the nice value, so the default stays at
  index 20 and each step is about ten percent of the processor. Only the
  superuser lowers it; `nice()` returns the new value less `NZERO`.
- **The mount table is the kernel's,** as Solaris made it: devfs serves
  `/dev/mnttab`, made afresh from the mount list on each read, in System
  V's format (special, mount point, type, options, time, by tabs), and
  `/etc/mnttab` on the image is a symbolic link to it. Each `struct vfs`
  records its device (ext2 names it; others give their type), mount
  point and time, and `VFS_RDONLY`, which `statvfs` reports as
  `ST_RDONLY`. The console now has a device number of its own (major 1).
- **mlibc** has the sysdeps, and `ttyname` from the device number
  (`/dev/console`, `/dev/pts/N`), which `tty` uses and which login needs
  to see that the console is marked secure; `clock_settime` sets the
  time through `stime`, to the nearest second.
- **The link-editor read its arguments out of order** on a glibc host:
  glibc's `getopt()` permutes `argv`, so positional options (`-z
  allextract`, `-B static`) came to apply to nothing. Its option string
  now begins with `+`. That had left mlibc's regex functions out of
  `libc.so.1`, which the utilities found.
- **Tests:** `utiltest.sh` checks text tools, files, links, modes and
  owners, times set by `touch -t`, the mount table and `df`, device
  numbers in `ls -l`, `tty`, `nice`, and more. Making `utimensat` ignore
  the modification time makes it fail.

## The interactive console (2026-11-14)

- **`make test-console`** (in `test-all`) types at the serial console
  as a person would: `tools/condrive`, a host tool, follows a script of
  `expect`, `send` and `sleep` lines (`usr/tests/console.script`) over
  QEMU's Unix socket. It logs in as root on the console (marked secure
  in `/etc/ttys`, which login can now see through `ttyname`), checks
  `/etc/profile`'s `PATH`, recalls history with `^P`, stops a command
  with `^C`, stops and continues one with `^Z` and `fg`, runs `ps`, logs
  out and in through a fresh getty, and halts, leaving the image clean.
  mksh's `sleep` is built in and runs in the shell, so the script uses
  `/bin/sleep` for a job to stop.
- **`/etc/profile`** sets `PATH` (`/sbin` and `/usr/sbin` for root),
  `TERM` and the umask. **`make run`** first repairs the root image with
  the host's `e2fsck -p`: a boot not ended by `halt` leaves it dirty,
  which the kernel mounts read-only, and there is no fsck on Belka yet.

## /proc and ps (2026-11-14)

- **IRIX's /proc,** System V Release 4.0's flat file system, not SVR4.2's
  directories (UnixWare's) nor Linux's or BSD's: `/proc/NNNNN` for each
  process (decimal, five digits or more), owned by its real user, mode
  0600, asked about with `ioctl()`; and IRIX's `/proc/pinfo/NNNNN`, mode
  0444, which answers only `PIOCPSINFO`, so that `ps` needs no
  privilege. `<sys/procfs.h>` has SVR4's ioctl number and field names in
  Belka's 64-bit layout (with `pr_euid` and `pr_egid` added, and IRIX's
  `pr_ctime`). The kernel mounts it on `/proc` at boot.
- **Only `PIOCPSINFO` so far:** the state letter (O, R, S, T, Z), ids,
  nice value, priority and class, address-space size, processor time,
  start time, controlling terminal, command name and arguments (kept at
  exec, `p_psargs`). Reading a process's address space and the
  debugging ioctls are for later; `read()` gives `EIO`.
- **Nodes:** the two directories are static; a process's file is a
  private vnode made at each lookup, holding only the process id, and
  freed (after leaving the name cache) when unreferenced, so a file
  whose process has gone answers `ENOENT`. `p_as` is now replaced under
  `proctree_lock` (exec, exit), so `/proc` can measure another
  process's address space.
- **`ps`** (`usr/bin/ps`, Belka's own) is System V's: `-e`/`-A`, `-a`,
  `-d`, `-f`, `-l`, `-p`, `-t` and `-u`, with its column layouts, over
  `/proc/pinfo`.
- **Tests:** boottest checks owners and modes, the listing, init and
  itself, a stopped child (T), a zombie (Z), and that a non-root
  process is refused init's file but not its pinfo; utiltest and the
  console session run `ps`. Reporting no stopped state makes boottest
  fail.

## Terminal descriptions (decided 2026-11-14)

- **terminfo, not termcap,** when curses and full-screen programs come:
  System V's compiled database, as SVR4 and UnixWare had and as curses
  expects. Belka's getty needs neither.
- **NetBSD's** (built 2026-11-14), not ncurses: libterminfo (which also
  answers the termcap calls), tic, infocmp and tput, plain C with no
  configure step. Its compiled database is NetBSD's one constant
  database, `/usr/share/misc/terminfo.cdb`, not SVR4's tree of files.
  The descriptions are ncurses's source (MIT-style licence).
- **Compiled on Belka:** NetBSD generates libterminfo's `hash.c` with
  its scripts and nbperf, and builds the database and some built-in
  descriptions by running tic at build time. Belka runs nothing built
  from imported code on the host, so `tools/terminfo-hash.awk` makes
  `hash.c` (a plain search for the perfect hash), `termcap_hash.c` is
  written by hand, there are no built-in descriptions, and `/etc/rc`
  compiles the database at boot from the source on the image, when it
  is missing or older. That takes a second or two.
- `clear` is a script over `tput`. utiltest checks the database, tput,
  clear and infocmp.

## utmpx (2026-11-14)

- **The records are System V's,** `/var/adm/utmpx` and `/var/adm/wtmpx`
  (Belka's mlibc ABI has its own `<utmpx.h>`, musl's struct with these
  paths), kept through mlibc's POSIX functions.
- **Who writes them:** init (built with `SUPPORT_UTMPX`) writes the boot
  and down records and each getty's `LOGIN_PROCESS`, and marks a line's
  entry dead when its session ends; login writes the `USER_PROCESS`
  entry, through NetBSD libutil's `loginx`, `logoutx` and `logwtmpx` in
  the compat library. `who` lists the logins. Not kept: the remote
  address (there is no networking), NetBSD's lastlogx database, and the
  old utmp.
- **mlibc fixes:** `pututxline` now writes over the entry it names
  instead of always appending (else a logout left the login listed), and
  `getutxline` matches entries by their own type.
- **Tests:** boottest checks the boot record, the console's getty and a
  login in utmpx, the login in wtmpx, and `who`; the console session
  checks that after logging out and in there is one login on the
  console. Appending again leaves two.

## ed and passwd (2026-11-14)

- **ed** is NetBSD's, static in `/bin` so that it works when little else
  does, with its old command forms and without DES. (Superseded: it goes
  in `/sbin`; see
  [The file system hierarchy](#the-file-system-hierarchy-2026-11-23).)
- **passwd** is Belka's own (`usr/bin/passwd`), set-user-ID root: a user
  changes their own password after giving the old one, the superuser
  anyone's. The new one is asked twice, hashed with `$sha1$` under a new
  salt (8 characters, about 18,500 to 24,680 rounds), and written to
  `/etc/passwd` through `/etc/ptmp`, the lock, renamed over it. There was
  no shadow file yet, so the hashes were in `/etc/passwd` (until
  2026-11-16; see The shadow password file).
- **Tests:** in boottest's session the test user changes the password;
  then the old one is refused and the new one logs in. Writing the old
  hash back makes it fail.

## sed, grep, awk, curses and vi (2026-11-15)

- **sed, grep and awk** are NetBSD's: its sed, its grep (egrep and fgrep
  are links; no gzip, bzip2 or message catalogues), and the One True AWK
  as NetBSD keeps it, built from the parser its dist ships so that no
  yacc runs. All three are dynamic, in `/usr/bin`.
- **regex:** sed and grep need NetBSD's regex (`REG_STARTEND`, the GNU
  extensions behind `sed -g`), which mlibc's lacks. It goes in the
  compat library under names of its own (`compat_regcomp` and the rest),
  so that it never stands in for mlibc's, whose `regex_t` differs. ed
  now uses it too. fts(3) comes along for `grep -r`.
- **curses is NetBSD's libcurses**, the system's one curses, over the
  libterminfo and `terminfo.cdb` already there. ncurses was not taken:
  it brings a second terminfo reader and database format, and its build
  runs its own generator programs on the host. Two of libcurses's files
  (`inchstr.c`, `instr.c`) have a licence with an advertising clause and
  were left out; Belka's `instr.c` supplies those functions over the
  public interface.
- **curses and stream orientation:** curses writes control strings to
  its stream as bytes and characters with `putwc`. C fixes a stream's
  orientation at its first write and mlibc enforces it, where NetBSD's
  stdio lets the two mix, so curses (patched, `BELKA_BYTE_PUTWC`)
  converts each character with `wcrtomb` and writes bytes.
- **vi is nvi 1.81.6**, as NetBSD keeps it, with wide characters, its
  own regex, and its lines in db(3)'s recno; ex and view are links.
  NetBSD's db(3) (btree, hash, recno, mpool) replaces the compat
  library's small in-memory table. nvi's configuration is NetBSD's but
  for iconv (mlibc has none). It locks the files it edits with flock
  (see Record locks). Recovery files go in `/var/tmp/vi.recover`.
- **Generated files:** nvi's numbered tables (options, ex commands, ipc
  messages) are made by `tools/nvi-defs.awk` and its prototypes by sed,
  libcurses's `fileio.h` is kept by hand; none of the imported
  generators runs on the host.
- **The console's attributes:** its vnode answered with a fixed owner
  and mode and refused changes, so neither login (which gives the
  terminal to whoever logs in) nor vi's `mesg` could change them. It now
  keeps them as a device node does, and checks access by them.
- **Tests:** utiltest checks sed, grep, awk and ex in batch mode on
  Belka; the console test edits a file with vi (insert, delete and put,
  substitute, search, undo, write).

## Record locks (2026-11-15)

- **fcntl's record locks** (`F_GETLK`, `F_SETLK`, `F_SETLKW`), with
  System V's numbers, in `kern/vfs_reclock.c`: shared and exclusive
  locks on byte ranges, which may run past the end of the file. They
  are advisory.
- **Owned by the process:** its locks on a file are one set whatever
  descriptor it uses, replaced range by range (a lock that sticks out is
  split; touching ones of a type are joined). They are not inherited
  across fork, and all of them go when the process closes any
  descriptor for the file, and so at exit.
- **Waiting:** `F_SETLKW` sleeps until the range is free, ends with
  `EINTR` (or a restart) for a signal, and fails with `EDEADLK` when the
  wait would close a circle of waiting owners. Each waiting thread (not
  process: two LWPs of one process may wait at once) puts the owner it
  acts for and the one it waits for on a list of waiters, which the
  check follows.
- **flock (2026-11-16)** is BSD's, a call of its own (228): a whole-file
  lock owned by the open file, so dups and a fork's child share it, and
  it goes with `LOCK_UN` or the file's last close. A change is made as
  BSD makes it, by giving the lock up first, so two holders of a shared
  lock asking for an exclusive one do not wait for each other; flock's
  waits are not checked for deadlock, as in BSD. flock and fcntl locks
  meet in one list and refuse each other, as any two owners' locks do;
  `F_GETLK` reports a flock lock with `l_pid` -1.
- **A limit:** at most `reclock_max` (8192) locks in all; a request that
  needs more fails with `ENOLCK`, rather than letting a process exhaust
  kernel memory (a KM_SLEEP allocation that cannot be met panics). An
  unlock that splits nothing needs no new record, so it always works.
- **Structure:** each vnode has a list of its locks (`v_locks`), and one
  mutex covers them all, with one synchronisation variable that is
  broadcast whenever a lock goes or weakens. Per-vnode locking can come
  if contention shows. A lock set while another LWP closed the
  descriptor is dropped again, as the close would have taken it.
- **struct flock** is Belka's native layout, the C library's: no
  `l_sysid`, which only remote locks use. Remote locks are postponed.
- **Not done:** mandatory locking (System V's set-group-ID files whose
  reads and writes honour the locks) is left out for now.
- **Tests:** libctest on ext2 and tmpfs (conflicts, splitting, ranges,
  close and exit, waiting, `EDEADLK`, `EINTR`, lockf; flock's sharing by
  dup and fork, its other open files, waits, meeting fcntl; `ENOLCK`);
  utiltest checks that a second ex cannot write a file the first has
  locked.

## The shadow password file (2026-11-16)

- **/etc/shadow** holds the hashes, in System V's nine fields (name,
  hash, day of the last change, then ageing fields left empty), root's
  and mode 0400. `/etc/passwd` says `x`. The hashing is unchanged
  (`$sha1$`); a stronger scheme waits for PAM.
- **Readers:** login and init (NetBSD's, patched under `BELKA_SHADOW`)
  take the hash through `compat_shadow`, which puts it in place of the
  `x` in mlibc's getpwnam entry. That library allocates each field and
  frees it at its next call, so the hash is handed over the same way.
- **passwd** reads and writes `/etc/shadow` and records the day of the
  change. It holds the password files' lock while it writes:
  `lckpwdf()`, now in mlibc, a write lock on `/etc/.pwd.lock` tried each
  second for up to 15 seconds, as System V has it. It writes
  `/etc/stmp`, mode 0400, and renames it over `/etc/shadow`.
- **Ageing (2026-11-16)** is System V's, from the shadow fields (login,
  patched under `BELKA_SHADOW`, and `compat_shadow_age`): an account
  past its expiry day is refused, and warned of before it; a last change
  of 0 (`passwd -f`) or a password older than `max` days makes the user
  choose a new one before the login goes on, through login's own path,
  which runs passwd once unprivileged, rather than NetBSD's outright
  refusal; one expired more than `inact` days ago is refused; one within
  `warn` days of its end is warned of. passwd keeps users to `min` days
  between changes, and gives the superuser `-n`, `-x`, `-w`, `-f`, `-l`
  (`*LK*`) and `-d`, and anyone `-s`, the state in System V's form.
- **crypt's failure** is libxcrypt's `*0` (or `*1`), not NULL: login and
  su compare its answer without looking for NULL, so a locked account
  crashed login.
- **su** is NetBSD's, without PAM: the hash from `/etc/shadow`; only
  members of `wheel` may become root.
- **lastlogx:** the "Last login" line. NetBSD's `getlastlogx` and
  `updlastlogx` are Belka's own in the compat library: a db(3) hash by
  uid in `/var/adm/lastlogx`, under `flock` locks.
- **Tests:** boottest: the user cannot read `/etc/shadow`; after passwd
  it is still root's and 0400, with a new hash and today's date; the old
  password fails and the new one works, and that login names the last.
  On test3: the change `passwd -f` makes due is asked for at login, the
  warning, `min`, an expired account and a locked one. su: refused to
  root outside `wheel`, test2 with its password, not without.

## Utilities, mount and rc.d (2026-11-16)

- **ksenon-utils' own suite runs on Belka** (boottest, over a directory
  of just the 45 utilities): 525 checks, all passing. Its harness was
  made to run on BSD-style systems too (still 554 of 554 on GNU/Linux):
  file times through BSD's `stat -f` where there is no GNU `stat -c`,
  a deep tree built and read a directory at a time, and none of GNU's
  `head -c` and bare `nice`.
- **What it found, in mlibc:** `getopt()` permuted operands as glibc's
  does, so NetBSD's find took its expression for paths; it now stops at
  the first operand on Belka (`MLIBC_POSIX_GETOPT`; `getopt_long` keeps
  GNU's permutation). `getopt` also kept its place in a word after a
  cluster ended it (`grep -cv -e PAT` failed), and refused an
  option-argument beginning with `-`. `mktime` and `timegm` did not
  normalise a `struct tm`, so touch took a 13th month.
- **New tools:** NetBSD's mktemp, seq, stat (readlink), find, xargs,
  getconf and hostname. find's `-fstype local` takes every Belka file
  system as local (a two-line patch). Their BSD needs are compat stand-
  ins: `st_flags` reads a spare stat field (Belka has no file flags),
  `major` and `minor` in Belka's encoding (not mlibc's Linux one), a
  small `parsedate` of Belka's own, `sys_signame`, `strmode`,
  `setmode` (NetBSD's) and the rest.
- **mount(2) and umount(2)** are System V's (21, 22): `MS_DATA` with a
  type name; ext2fs on a disk's block device, tmpfs on any name, and
  `MS_RDONLY`; the superuser's. devfs has a block node per disk
  (`/dev/vd0`, major 6), not yet readable (superseded: see
  [FAT](#fat-dosfs-newfs_msdos-and-fsck_msdos-2026-11-29)). The mount
  table names a disk by its node. `mount` and `umount` are Belka's own,
  System V's, over `/etc/vfstab`; `/tmp` is a tmpfs, 1777. Not yet:
  remounting, nosuid, file system options.
- **rc.d:** NetBSD's `rc.subr` and its marker scripts, Belka's own
  `rcorder` (NetBSD's has a four-clause licence with an advertising
  clause), and `/etc/rc` as a small driver of its own: NetBSD's `rc`
  needs NetBSD's `sh` (`fdflags`) for its boot log. Belka's scripts:
  `mountall` (provides NetBSD's mountcrit stages), `terminfo`,
  `hostname` (rc.conf's `hostname` or `/etc/myname`). There is no
  `rc.shutdown` yet: halt and reboot go straight to uadmin.
- **sysinfo(2)** (139, System V's) reports the uname names and lets the
  superuser set the host name, which `sethostname` uses.

## Signal values and waits (2026-11-17)

- `sigqueue` (229, a Belka number) sends a signal with an application
  value to one positive PID, using `kill`'s permission checks. Signal
  zero checks access without sending anything. The first pending
  standard signal keeps its `siginfo`, including any `SI_QUEUE` value.
  Repeated signals coalesce under the existing posting rule.
- mlibc exposes `sigqueue`, `sigtimedwait`, `sigwaitinfo` and `sigwait`.
  The synchronous waits use the existing `sigwait` syscall (194).
  `sigwait` returns an error number directly and resumes after `EINTR`.

## Delayed terminal suspend (2026-11-17)

- POSIX.1-2001 reserves `VDSUSP` as an XSI extension. Belka follows
  Solaris `termio(4I)` for timing: with `ISIG` and `IEXTEN` set, the
  input queue marks the character and a foreground read posts `SIGTSTP`
  when it reaches the mark. The mark is consumed, and a read returns
  any preceding bytes before processing the remaining input on the
  next read. `VLNEXT` quotes the character as usual.
- [POSIX.1-2001 `<termios.h>`](https://www.gaertner.de/~neitzel/susv3/basedefs/termios.h.html)
  and [Solaris `termio(4I)`](https://docs.oracle.com/cd/E88353_01/html/E37851/termio-4i.html).

## Serial carrier loss (2026-11-17)

- The 16550 console handles a falling data-carrier-detect interrupt.
  With `CLOCAL` clear, the terminal sends `SIGHUP` to the controlling
  process. Reads see EOF, writes fail with `EIO`, and `poll` reports
  `POLLHUP`. The next open after the last console file closes clears
  the hangup. The built-in console defaults to `CLOCAL` for direct
  serial connections, and getty preserves it.
- Connection setup does not wait for carrier, and closing the console
  does not lower DTR. These are separate modem-control operations.
- [POSIX.1-2001 `<termios.h>`](https://www.gaertner.de/~neitzel/susv3/basedefs/termios.h.html)
  and [Solaris `termio(4I)`](https://docs.oracle.com/cd/E88353_01/html/E37851/termio-4i.html).

## Asynchronous and real-time signal options (2026-11-17)

The real-time option is superseded by [Real-time signals](#real-time-signals-2026-11-17).

- Belka reports `_POSIX_ASYNCHRONOUS_IO` and `_POSIX_REALTIME_SIGNALS`
  as unsupported in `<unistd.h>` and through `sysconf`. Both are
  options in [POSIX.1-2001 `<unistd.h>`](https://www.gaertner.de/~neitzel/susv3/basedefs/unistd.h.html).
  `sigqueue` for the existing standard signals remains available.
- POSIX AIO completion with `SIGEV_SIGNAL` posts the signal selected
  by the application in `aio_sigevent`. STREAMS readiness via
  `I_SETSIG` and `SIGPOLL` is a separate interface.
  [POSIX.1-2001 signal generation](https://www.gaertner.de/~neitzel/susv3/functions/xsh_chap02_04.html),
  [Solaris STREAMS Programming Guide](https://docs.oracle.com/cd/E53394_01/html/E54835/appmech3-30379.html).

## STREAMS signal registration (2026-11-17)

- The initial STREAMS endpoint is `/dev/strloop`. Each open creates a
  private stream and bounded loopback queue. `read`, `write` and `poll`
  exercise band-zero data and flow control through the normal file API.
  Modules, priority band queues and `getmsg`/`putmsg` remain to be added.
- `I_SETSIG` and `I_GETSIG` use the System V ioctl and mask values.
  Registration is per process and stream. A forked process can register
  on the inherited descriptor independently. Closing a descriptor for
  the stream removes the closing process's registration, including
  when another descriptor still refers to the stream. Ordinary data
  arriving at the head and a full queue becoming writable generate
  `SIGPOLL` with `POLL_IN` and `POLL_OUT` respectively and band zero.
- [POSIX.1-2001 `<stropts.h>`](https://www.gaertner.de/~neitzel/susv3/basedefs/stropts.h.html),
  [Solaris `close(2)`](https://docs.oracle.com/cd/E19683-01/816-5213/6mbcef4an/index.html),
  [Solaris STREAMS signal events](https://docs.oracle.com/cd/E53394_01/html/E54835/appmech3-30379.html).

## Urgent data on local sockets (2026-11-17)

- The first socket endpoint is an unnamed, connected `AF_UNIX`
  `SOCK_STREAM` pair. Its receive queues support ordinary byte I/O,
  `send` and `recv`, and one out-of-band byte at a time. The mark
  separates ordinary bytes queued before and after the urgent byte.
  `sockatmark` and `POLLPRI` expose this state.
- `F_SETOWN` selects a process or process group and `F_GETOWN`
  returns the selection. Urgent arrival posts `SIGURG` to eligible
  recipients using the registration credentials. Process and group
  identities prevent an old registration from signaling a recycled ID.
- This local transport uses Belka's existing socket ABI constants.
  Named sockets, STREAMS TPI providers, ancillary messages and
  `SO_OOBINLINE` remain to be added. (`sendmsg` and `recvmsg`, without
  ancillary data: see [DHCP](#dhcp-2026-11-23).)
- [POSIX.1-2001 socket behavior](https://www.gaertner.de/~neitzel/susv3/functions/xsh_chap02_10.html),
  [descriptor ownership](https://www.gaertner.de/~neitzel/susv3/basedefs/fcntl.h.html),
  and [socketpair](https://www.gaertner.de/~neitzel/susv3/functions/socketpair.html).

## Pathname sockets and pipe creation (2026-11-17)

- Local stream sockets expose `socket`, `bind`, `listen`, `connect`,
  `accept`, and `accept4`. Binding creates a socket inode on tmpfs or
  ext2 and associates the listener with its vnode. Rename and unlink
  have normal filesystem semantics. Closing leaves the pathname in
  place and releases queued endpoint files. Accepted streams use the
  same data and urgent signal path as socket pairs.
- POSIX pipes and named FIFOs share fifofs. `pipe2` installs both
  descriptors with nonblocking and close-on-exec flags atomically.
- [POSIX.1-2001 local sockets](https://www.gaertner.de/~neitzel/susv3/functions/xsh_chap02_10.html)
  and [accept](https://www.gaertner.de/~neitzel/susv3/functions/accept.html).

## Regular-file AIO completion (2026-11-17)

- mlibc queues `aio_read`, `aio_write`, and `aio_fsync` for a
  per-process worker and exposes completion through `aio_error`,
  `aio_return`, and `aio_suspend`. A private close-on-exec reference
  protects the open file from descriptor reuse without releasing the
  application's record locks when the worker closes its reference.
  Fork copies neither requests nor their private references.
- `SIGEV_SIGNAL` posts the requested signal with `SI_ASYNCIO` and the
  supplied value, once the result is available. `SIGEV_NONE` leaves
  the result available without posting a signal. Standard signals
  still coalesce. Cancellation, list I/O, and `SIGEV_THREAD` remain
  open, so the complete POSIX AIO option is still unavailable.
  Queued delivery is extended by [Real-time signals](#real-time-signals-2026-11-17).
- [POSIX.1-2001 asynchronous reads](https://www.gaertner.de/~neitzel/susv3/functions/aio_read.html)
  and [signal generation](https://www.gaertner.de/~neitzel/susv3/functions/xsh_chap02_04.html).

## Real-time signals (2026-11-17)

- The kernel and libc expose signals 35 through 64 and up to 32 queued
  records per receiving process. An exhausted queue returns `EAGAIN`
  to the sender. Masks, waits, and handlers cover the entire range.
- Pending real-time signals are selected by lowest signal number. Each
  number is consumed in arrival order among signals eligible for the
  calling LWP. Pending traditional signals keep their previous priority.
- Traditional signals coalesce for ordinary posts. Value-bearing
  `sigqueue` and AIO notifications use the queue when the disposition
  has `SA_SIGINFO`. The AIO worker publishes the result before posting
  the notification and retries if the receiving queue is full.
- [POSIX.1-2001 signal generation and delivery](https://www.gaertner.de/~neitzel/susv3/functions/xsh_chap02_04.html).

## tcsh interactive shell (2026-11-17)

- tcsh 6.24.16 is imported from the upstream release with its notices
  retained. Its archive checksum and the local patch are recorded in
  `contrib/tcsh/README.belka`.
- The GNU make build cross-compiles an 8-bit shell against mlibc and
  the NetBSD terminfo termcap interface. Target configuration lives in
  `usr/lib/compat/tcsh`. Generated declarations use the target
  preprocessor and host text tools.
- The root image installs `/bin/tcsh`, registers it in `/etc/shells`,
  and includes its licence notices in `/usr/share/licenses/tcsh`.
  mksh serves init, rc, and the initial login shell. Users can start
  tcsh explicitly.
- The console test covers version reporting, history recall, pathname
  completion, suspend, foreground resume, interruption, and returning
  to the login shell. tcsh selects `wait4` for child resource accounting.
- [Upstream tcsh release](https://astron.com/pub/tcsh/tcsh-6.24.16.tar.gz).

## Terminal settings utility (2026-11-17)

- NetBSD's BSD-licensed stty runs over Belka's System V termios.
  The port maps numerical baud rates to System V speed codes and uses
  tcflow for output start and stop. Tables expose the available flags
  and control characters.
- The gfmt1 save and restore path handles shared canonical and raw
  control-character slots and restores both speeds through cfsetispeed
  and cfsetospeed. The console test exercises echo, saved settings,
  window dimensions, and a baud-rate change.

## Changing login shells (2026-11-17)

- chsh is Belka's MIT-licensed utility over the System V text passwd
  file. Ordinary users authenticate against shadow, select a shell from
  /etc/shells, and may change their own account. The superuser may
  select another executable shell or account.
- It shares lckpwdf with passwd, rechecks the account under that lock,
  preserves other accounts and fields, ownership and mode, and replaces
  passwd with a flushed and synced temporary file in /etc.
- The PTY login test checks authentication failure, ownership restrictions,
  shell-list validation, a successful switch and restoration, and file
  permissions.

## Interactive pager (2026-11-17)

- NetBSD's less 458 is imported under its BSD-style Less License.
  The same executable provides more through its invocation name.
- Belka selects POSIX signal masking and the termcap interface supplied
  by NetBSD's terminfo library. The pager supports file viewing, pipes,
  forward and backward movement, and searching.
- The console test checks end and beginning jumps, a forward search,
  more-style paging, and terminal restoration on exit.

## Manual pages and mandoc (2026-11-17)

- mandoc 1.14.6 supplies man, apropos, whatis, and makewhatis from one
  executable. Its upstream ISC and BSD licences are retained. zlib 1.3.1
  supplies compressed-page input under the zlib licence. Release URLs
  and archive checksums are in the imports' README.belka files.
- The target configuration is in usr/lib/compat/mandoc. The formatter's
  wide-character writes are converted to bytes, because it shares stdout
  with byte-oriented output and mlibc enforces stream orientation.
- Installed pages live in /usr/share/man. The manpages rc.d script
  creates mandoc.db on the first boot. Administrators can rebuild it
  with makewhatis /usr/share/man after installing more pages.
- Boot tests cover man and mdoc formatting, UTF-8, indexed and unindexed
  lookup, and apropos and whatis searches. less is the default pager.

## Archive utilities (2026-11-17)

- NetBSD's pax supplies /bin/pax, /bin/tar, and /bin/cpio from one
  executable, preserving its BSD notices. The import uses the same
  netbsd-10 revision recorded in contrib/netbsd/README.belka.
- SMALL excludes mtree specification input and alternate account
  databases. Archive ownership uses the system passwd and group files.
  Compression options invoke external compression programs.
- The Belka adapters supply account-name lookups, default signal
  re-raising, and no-follow mode changes. Symlink modes have no
  representation on Belka; ordinary files are chmodded without
  following links. Terminal filename listings use the existing vis
  encoding through its single-character interface.
- Boot tests exercise tar, ustar pax, pax copy mode, cpio, payload
  integrity, hard links, symlinks, FIFOs, and malformed input.

## gzip compression (2026-11-17)

- NetBSD's two-clause BSD gzip supplies gzip, gunzip, gzcat, and zcat
  over the existing zlib. It uses the same netbsd-10 import revision.
  The gzip and legacy pack decoders are enabled. The optional bzip2,
  xz, lzip, and compress decoders are disabled.
- The port omits BSD file flags and the unavailable SIGINFO hook.
  mlibc maps its internal empty-path descriptor timestamp operation to
  Belka's existing null-path form. File modes and times survive gzip
  and gunzip.
- Boot tests cover streams, aliases, concatenated members, integrity
  checking, truncation, refusal to overwrite, metadata preservation,
  tar -z round trips, and compressed mandoc input.

## Source comparison and patches (2026-11-17)

- NetBSD's newer BSD diff and netbsd-10 patch provide /usr/bin/diff and
  /usr/bin/patch. The diff revision is recorded in its README.belka,
  because netbsd-10 used GNU diffutils. The individual BSD licences
  and notices, including Caldera's advertising clause, are retained.
- patch uses POSIX.1-2001 posix_madvise and derives directory-name
  lengths from d_name. It runs over the existing regex and compat
  library.
- Boot tests cover diff statuses, unified and recursive diffs, applying
  and reversing patches, dry runs, path stripping, rejected hunks,
  and preservation of an unmatched file.

## Local account administration (2026-11-17)

- Belka's MIT-licensed useradd, usermod, userdel, groupadd, groupmod, and
  groupdel maintain System V text passwd, shadow, and group files.
  NetBSD's user tools require master.passwd and pw_mkdb, so this utility
  uses Belka's existing account format.
- New users start with a locked password. The default primary group is
  users, home is /home/name (superseded: /usr/people/name; see
  [The file system hierarchy](#the-file-system-hierarchy-2026-11-23)),
  and shell is /bin/sh. Options cover explicit
  identifiers, primary and supplementary groups, comments, homes, shells,
  user/group renaming, and creation of home directories.
- User renaming updates shadow and supplementary memberships. Group GID
  changes update primary-group references. User deletion removes the
  account and memberships. Files and home contents are administered
  through the existing file utilities.
- The shared accounts helper takes the existing lckpwdf lock. It stages
  replacements and hard-linked backups for all three files in the
  root-only /etc/.accttxn directory on the same file system. A synced
  ready marker precedes publication; a committed marker follows the
  synced renames. Recovery rolls back an interrupted publication or
  cleans up a completed transaction. This is recoverable publication
  across the text files; readers can run between individual renames.
- The accounts rc.d script runs acctrecover before services. passwd and
  chsh also recover under the same lock before writing. Names and passwd
  records respect the current libc parser's limits; identifiers fit its
  signed integer representation, and supplementary groups respect the
  sysconf limit.
- Boot tests cover administration, locked passwords, permissions, name
  and identifier collisions, root-only access, concurrent writers,
  reconstructed interrupted and committed transactions, and recovery
  through chsh.

## File systems

1. **tmpfs**, for testing.
2. **ext2**, the first practical file system: a fresh MIT implementation
   modelled on NetBSD's `ext2fs` (see above).
3. **XFS**, specified from the published XFS design documents: on-disk
   format version 4 with version 2 directories. The Linux implementation
   is not followed. GPL sources (Linux `fs/xfs`, xfsprogs) are not to be
   used at all: not read, copied, paraphrased, or cited. Stock binaries
   may be run on disposable images as oracles (2026-12-05).
   The [V4 compatibility and extended timestamps proposal](xfs-v4.md)
   develops this direction and describes the integration stages.

## ABI

- **Native ABI:** AMD64 System V psABI, with system calls entered through
  the `syscall` instruction. Results come back System V style: carry
  clear with two values in %rax and %rdx, or carry set with the errno in
  %rax (see User processes above).
- **System call numbers and errno values** follow UnixWare where
  practical. Belka's own calls, for what UnixWare 2 does not have, are
  numbered from 210, after its last (2026-11-10); two use numbers it
  left free (181 and 182, the address waits).
- **Space is reserved** for a later UnixWare i386 ABI personality: its
  call gate, numbering, and structure layouts must remain implementable
  without renumbering the native table.

## Drivers

- **First driver interface:** deliberately simple, statically linked,
  and only for bring-up and testing.
- **Long term:** a simplified NetBSD-style autoconfiguration and driver
  model (`autoconf`, `bus_space`, `bus_dma`), so that drivers can be
  imported from the NetBSD tree with little change.
- **Initial set:** 16550 serial and framebuffer consoles; virtio block,
  network, and console; then AHCI, NVMe, e1000, and xHCI.

## STREAMS and networking

- **Classic SVR4 STREAMS** with multiprocessor synchronisation. The
  "next-generation STREAMS" redesign is deferred.
- **Network stack:** the UnixWare architecture (TCP/IP as STREAMS
  modules over DLPI drivers).
- **Socket interface** (decided 2026-11-07): a kernel socket layer that
  translates socket calls into TPI messages to the STREAMS transport
  providers, in the manner of later Solaris `sockfs`. UnixWare 2's
  user-library emulation over TLI and `sockmod` is not used. mlibc sees
  ordinary socket system calls.

## Userland and scope

- **C library:** mlibc, with a Belka system-dependent layer (see The C
  library above).
- **Out of scope for now:** MAC, ACLs, auditing, and other security
  features. Their hooks are not designed in until they are scheduled.

## Open questions

- **NetBSD network drivers under DLPI.** Imported drivers expect `ifnet`.
  A shim from `ifnet` to DLPI is needed whichever socket interface is
  chosen.

## Native development bootstrap (2026-11-18)

- Import NetBSD bmake, m4 and tsort, Berkeley yacc and flex. Install bmake
  explicitly, and GNU make 4.4.1 as gmake and make for Belka and GCC build
  compatibility. Preserve each upstream licence; GNU make remains GPL.
  Use the MIT/X11 install-sh for install. bmake has a small MIT sys.mk.
- GNU make uses fork and exec; posix_spawn remains disabled and unapproved.
  NetBSD m4 supplies macro processing for flex and illumos sources. Clear
  expected pipe-seek errors in flex so its cleanup closes the output pipe.
  mlibc freopen preserves the stream descriptor when dup2 is available.
- Cross-build the existing illumos link-editor and its ar, nm and sgsmsg
  for Belka. Keep the compatibility changes in the MIT port layer, with
  a separate CDDL ar change to create archive-replacement files atomically
  using mkstemp. ranlib delegates index rebuilding to ar -s.
- Install libc headers, start files, static libc, compiler builtins and
  lex support libraries. Include the linker sources and licence alongside
  a native relink recipe and its initial target objects and archives.
  Native relinking is a bootstrap stage, not full source self-hosting.
- GCC 14 or newer is the initial native compiler direction. A native
  assembler, GCC target/driver port, compiler dependencies, C++ runtime,
  muon and samurai remain before a full compiler/libc source bootstrap.
  PathScale is deferred until that compiler is ready. See
  [native development](../native-development.md) for the staged workflow.

## Native GCC target and assembler (2026-11-18)

This replaces the compiler/assembler status in [Native development
bootstrap](#native-development-bootstrap-2026-11-18).

- GCC 14.2.0 and GNU as 2.43 are optional bootstrap tools. Preserve their
  upstream licences and ship small target patches with pinned, verified
  release archives rather than importing complete generated source trees.
  Keep illumos ld as the linker, with driver specifications for its
  interpreter, shared-object, static and PIE options.
- Build separate host cross and native compilers for amd64 LP64. Supply
  static libgcc/libstdc++ and GMP/MPFR/MPC libraries and headers. Disable
  multilib, LTO, plugins and optional runtimes in the initial port.
  posix_spawn remains disabled; tools avoid sbrk-based heap-size probes.
- Combine GCC's exception-registration CRT with Belka's libc array
  boundaries without defining __dso_handle twice. Finalize the executable
  handle before unregistering its unwind information, and omit executable
  array markers from shared libraries. Keep unwind tables read-only to match mlibc and illumos link semantics.
- Support amd64 ELF 32-bit signed and unsigned dynamic relocations with
  width-correct writes and overflow checks. For text relocations,
  temporarily permit writes to non-writable load segments and restore
  their original permissions before initializers run.
- Physical-memory sysconf queries report an indeterminate value until a
  kernel interface exists. Do not invent a memory count for compiler
  heuristics. Full native GCC source bootstrap and native muon/samurai
  remain separate acceptance work; see [native development](../native-development.md).

## Pipe writer notification race (2026-11-19)

- A writer drops fn_lock to notify readers and pollers before waiting for
  room. Recheck both reader presence and room under fn_lock after those
  callbacks; a reader can drain the pipe and issue its wakeup during the
  unlocked interval. Enter the writer wait only while its predicate is
  still false. This fixes the lost wakeup exposed by extracting the native
  libc source archive through gzip and tar. The existing lock order and
  pipe ABI remain unchanged.
- Exercise sustained writes larger than the pipe capacity with a bounded
  user-mode regression, checking byte order, completion and child status.

## Native build tools and libc source kit (2026-11-19)

This replaces the muon/samurai status in [Native GCC target and
assembler](#native-gcc-target-and-assembler-2026-11-18).

- Import samurai 1.3 and muon 0.7.1 with upstream licences and source
  hashes. Use external samurai, also installed as ninja, rather than
  embedding another job runner in muon. Keep job launch on fork/exec;
  posix_spawn remains unapproved.
- Recognise Belka in muon's machine and GCC toolchain selection. Use
  illumos link-editor options for shared libraries, SONAMEs, search paths
  and archive groups. Do not add a GNU linker or network dependency.
- Provide an explicit offline mlibc source kit with its pinned subprojects
  and overlays. Record revisions and omit Git metadata. Build static and
  shared libraries into a separate sysroot and test with that sysroot
  before replacing installed libraries. Preserve the illumos option
  adapter for mlibc's explicit GNU version scripts, using POSIX nm output.
- Increase optional compiler images to 32768 inodes to accommodate source
  extraction and object files; retain the normal image's inode count.
  See [native development](../native-development.md) for commands.

## Existing mkdir targets (2026-11-19)

- Follow [POSIX.1-2001 mkdir](https://pubs.opengroup.org/onlinepubs/009695399/functions/mkdir.html)
  for existing directories, including root and a final dot: return EEXIST.
  When parent lookup rejects a non-creatable parent/name pair with EINVAL,
  mkdir resolves the whole target and reports existence or the lookup error.
  This replaces mkdir's earlier EINVAL result for root; parent lookup itself
  and the rename/removal rules are unchanged. GCC's libcody build exposed
  the discrepancy through mkdir -p ./.

## Executable text files and PATH search (2026-11-19)

- Follow the [POSIX.1-2001 exec interfaces](https://pubs.opengroup.org/onlinepubs/009695399/functions/exec.html):
  execlp and execvp interpret an executable text file through the shell when
  execve returns ENOEXEC. Keep execve's error unchanged. Empty components of
  PATH search the current directory, including leading and trailing ones.
- Select /bin/sh with the sh utility personality. Passing the caller's
  name as the interpreter's name can select mksh's restricted mode when
  that name starts with r; GCC's generated ranlib script exposed this.
  Preserve the script path, subsequent arguments and environment. Test
  both static and shared libc, including arguments containing spaces and
  empty arguments. No kernel executable-format or syscall ABI change is
  involved.

## Native GCC source bootstrap kit (2026-11-19)

This extends [Native GCC target and assembler](#native-gcc-target-and-assembler-2026-11-18)
with an offline source bootstrap workflow; acceptance requires completion
of the three-stage build and comparison.

- Package the patched GCC 14.2.0 tree and pinned GMP, MPFR and MPC sources
  separately from sources used by host cross-builds. Keep installation
  under a staging directory until its compiler has been validated. Do not
  replace the installed compiler during the bootstrap.
- Supply optional GNU binutils object utilities from the existing pinned
  release. Keep illumos ld, ar and nm as the defaults. Restrict GNU strip
  use to bootstrap objects and archives; preserve illumos-linked dynamic
  executables when building images.
- Have libgcc build and install Belka's CRT array-boundary objects in
  addition to GCC's exception-registration CRT. Use POSIX tail syntax in
  the assembler probe. Continue to disable posix_spawn and sbrk probes.
- Use an 8 GB optional source-kit image with 262144 inodes. Recommend
  4 GB guest memory and one build job: the x86 machine-description
  generator alone exceeded a gigabyte in a measured host run.

## Reopened stream indicators (2026-11-19)

- Follow [POSIX.1-2001 freopen](https://pubs.opengroup.org/onlinepubs/009695399/functions/freopen.html):
  clear the stream's error and EOF indicators on reopening, alongside its
  existing orientation and conversion-state reset. Retain the descriptor
  preservation established for native build tools.
- GCC fixincludes first consumes its filename list to EOF, then reopens
  stdin before reusing it for a header filter. A stale EOF indicator made
  that filter stop after one buffer and produce a truncated header. Cover
  reopening streams after both EOF and read errors in the static/shared
  libc regression suite.

## Native GCC runtime selection and acceptance (2026-11-19)

This completes the initial acceptance work described in
[Native GCC source bootstrap kit](#native-gcc-source-bootstrap-kit-2026-11-19).

- Keep /usr/lib64 in GCC's standard startup-file and library search list.
  Do not inject an early -L/usr/lib64 through LINK_SPEC: explicit user
  directories and the compiler's private runtime directories must retain
  their normal precedence. Test this by linking against a user archive
  that shadows a system library.
- Validate a staged compiler using its own cc1/cc1plus, libgcc, libstdc++
  and Belka CRT objects. Exercise static and dynamic C/C++, PIE, TLS,
  exceptions, threads and shared libraries before replacing system tools.
- GCC 14.2.0 completed three native stages and the stage-two/stage-three
  object comparison under QEMU TCG. The run started with 4 GB and one job
  and finished with 8 GB and two jobs. The library-search correction was
  applied afterward, the drivers rebuilt natively, and all 46 staged
  compiler/runtime checks passed. The full comparison has not been
  repeated with that driver-only change; the DejaGNU suite remains future
  verification. Keep these limits explicit in the native development guide.

## Shareable process resource ownership (2026-11-20)

- Address spaces carry an atomic ownership count. as_alloc supplies one
  reference, as_hold adds another, and as_free releases it. Only the last
  release destroys segments and page tables; all processors must have
  stopped using the address space before that final release.
- Move descriptor arrays and close-on-exec flags into a separately owned
  table with its own mutex. Process limits remain under p_lock; the table
  mutex precedes p_lock when checking a descriptor limit. File release and
  record-lock cleanup run after dropping the table mutex.
- An exiting owner releases its own record locks and STREAMS registration
  while preserving the shared table's file references for remaining
  owners. Exec first obtains a private table, then closes its marked
  descriptors. Fork still copies the table and omits private AIO references.
- These ownership rules prepare process resources for sproc creation.
  They replace the original assumption that a process exclusively owns
  its address space and descriptor arrays; they do not change syscall
  numbers or expose a share-group creation interface yet.

## Share-group creation and control (2026-11-20)

This extends [Shareable process resource ownership](#shareable-process-resource-ownership-2026-11-20)
with independently implemented sproc interfaces and replaces process-local
heap bookkeeping with address-space-owned heap state.

- Assign Belka extension syscall numbers 242–245 to sproc, sprocsp, prctl
  and procblk. Preserve the existing System V carry/error and two-register
  result convention. Public sharing flags and supported control option
  values follow the documented interface; this is not IRIX binary ABI
  compatibility. Unknown control options return EINVAL.
- Members are separate, waitable processes with independent signals and
  timers. A creator becomes a member with all sharing permissions. Child
  sharing can only narrow its parent's permissions. A process cannot mix
  sproc membership with the historical use of multiple LWPs until exec.
- Share address spaces and descriptor tables by ownership reference.
  Synchronize directory, umask, soft file-size limit and credential
  snapshots through group master versions at syscall and user-return
  boundaries. Credential synchronization copies full credentials for a
  privileged recipient and only effective uid/gid for other recipients.
  Serialize group membership under proctree_lock and its master state
  under sg_lock; keep filesystem operations outside these locks.
- Reserve automatic stacks top-down in the common address space and
  allocate their pages on demand. Use the stack limit by default, or
  64 MB for an unlimited limit. These are full virtual reservations,
  rather than incrementally grown stack regions. Retain the creator's
  original stack until the address space dies; release automatic member
  stacks on exit/exec. Caller-supplied stacks remain caller-owned.
- Keep heap extent and its mutex in the address space so shared brk calls
  operate on one extent. Ordinary fork makes a private copy of the entire
  shared layout, including stacks, without joining the group. Exec leaves
  the group, obtains a private descriptor table before close-on-exec, and
  installs a new address space. Surviving members continue after creator
  exit. Members share their creator's fair-share scheduling job.
- Implement counted process blocking, unblock credits, group operations,
  exit/abort notifications, parent-exit SIGHUP, unblock-on-exec/exit and
  group queries. Preserve range and permission checks without reproducing
  the reference's undefined success result for group blocking. Stack-limit
  control respects Belka's existing restriction on unprivileged hard-limit
  increases.
- On amd64, retain callee-saved registers and floating-point controls,
  reset floating-point registers, and enter with the normal C stack
  alignment. Use separate FS bases for libc TLS. An optional sixth raw
  creation argument supplies a private-data pointer and a one-byte
  retirement address; zero supplies neither. The kernel writes retirement
  only after the process can no longer return to the old user context.
- mlibc prepares a separate initialized TCB before making a child runnable,
  with a unique logical lock-owner id within the shared VM. Its runtime
  linker tracks allocation bases and retirement bytes; subsequent creation
  and successful exit waits reclaim retired TLS and local metadata. A
  child callback returns through exit(0); group exits release libc's exit
  guard so survivors can also exit. PR_NOLIBC skips fresh TLS allocation
  and leaves concurrent libc use to the caller. Raw test children use no
  libc TLS and call only the raw syscall helpers.
- This step does not add per-member mapping overlays/MAP_LOCAL, a fixed
  PRDA, address attachment, gang scheduling controls or checkpoint PID
  selection. Private-address-space creation has fork-like libc lock
  constraints when other members are concurrently using the runtime.
- Cover both static and shared libc. GNU strip was observed removing
  initialized TLS from an illumos-linked static executable's file-backed
  LOAD range. Link installed static tests again with the link-editor's -s
  option, preserving TLS and keeping the test images small.

## The network stack plan (2026-11-22)

- **Whose code:** Belka's own. IP, ARP, ICMP, UDP and TCP are written
  from the RFCs as STREAMS modules and drivers, under MIT, in the
  architecture fixed above (TCP/IP over DLPI, sockfs over TPI). Neither
  NetBSD's netinet nor lwIP is imported: both are built around their
  own buffers, interfaces and threading, and adapting them to queues
  and messages would rewrite most of them.
- **IPv4 first, IPv6-ready:** the first stack is IPv4 with ARP and
  ICMP. Transport modules, TPI addresses and sockfs take their address
  family from the message, not from fixed `sockaddr_in` layouts, so
  IPv6 (with neighbour discovery and ICMPv6) is added beside IPv4
  rather than through it.
- **Order:** (1) the STREAMS framework (messages, queues, put and
  service procedures, multiprocessor synchronisation, the stream head,
  `getmsg`/`putmsg`, module push and pop); (2) multiplexors (`I_LINK`,
  `I_PLINK`); (3) virtio-net as a DLPI style 1 driver; (4) ARP and IPv4
  with ICMP, linked over the DLPI streams, and interface configuration;
  (5) UDP and the sockfs translation to TPI for `AF_INET`
  `SOCK_DGRAM`; (6) TCP; (7) the userland (`ifconfig`, `route`,
  `ping`, `netstat`, a resolver configuration). QEMU's user-mode
  network is the test peer, so the tests need no host privilege.
- **Deferred:** IPv6 (see [IPv6 host support](#ipv6-host-support-2026-12-01)),
  congestion control beyond the RFC 5681 basics,
  SACK, multicast routing, IPsec, and NetBSD drivers through an `ifnet`
  shim (the open question above).

## The STREAMS framework (2026-11-22)

- **Messages** are `mblk_t` and `dblk_t` with the DDI names and
  behaviour: `allocb`, `freeb`, `freemsg`, `dupb`, `dupmsg`, `copyb`,
  `copymsg`, `msgdsize`, `pullupmsg`, `adjmsg`, `linkb`, `unlinkb`,
  `esballoc`. A data block and its buffer are one allocation for small
  sizes. Reference counts are atomic, so a duplicate may be freed on
  any processor.
- **Queues** are `queue_t` pairs with `qinit`, `module_info` and
  `streamtab`, and the DDI queue routines: `putq`, `getq`, `putbq`,
  `insq`, `rmvq`, `flushq`, `flushband`, `qenable`, `noenable`,
  `enableok`, `canput`, `canputnext`, `bcanput`, `bcanputnext`,
  `put`, `putnext`, `qreply`, `putctl`, `putctl1`, `qsize`. Messages are
  ordered high priority first, then by band, then by arrival. Band
  flow control has a `qband` per band in use.
- **Synchronisation** is by synchronisation queues, Belka's own design
  in the manner of Solaris perimeters. A module or driver declares a
  level when it is registered: one per queue pair (the default) or one
  per module (shared by every instance). Its put and service
  procedures, its open and close, and its timeout and buffer callbacks
  run only while their syncq is claimed, one thread at a time. A put
  to a claimed syncq is not a wait: the message is left on the syncq
  and run by the thread that holds it before it lets go, so no lock is
  held across a call into another module and calls in a loop (a
  `qreply` into the caller's own pair) cannot recurse. A procedure
  without a syncq (Solaris's "MT-hot") is not offered until a module
  needs one.
- **Context:** put and service procedures run in thread context.
  Interrupt handlers and callouts do not call `put`; they use `putq`
  and `qenable` (queue state is under an interrupt-safe spin lock), and
  `qtimeout` and `qbufcall` callbacks are moved into thread context.
  STREAMS service threads, one per processor, run the syncqs that have
  work.
- **Topology:** `q_next`, and Belka's private back links for
  back-enabling, change only while the stream's plumbing lock and the
  syncqs of every queue pair whose links change are held (claimed in
  address order, so two plumbing operations cannot deadlock over a
  shared per-module syncq). Walks of more than one hop (`canputnext`
  and back-enabling) take the stream's spin lock.
- **Stream head:** read modes (`RNORM`, `RMSGD`, `RMSGN`, with
  `RPROTNORM`, `RPROTDAT`, `RPROTDIS`), `getmsg`, `putmsg`, `getpmsg`,
  `putpmsg`, `I_PUSH`, `I_POP`, `I_LOOK`, `I_FIND`, `I_FLUSH`,
  `I_FLUSHBAND`, `I_NREAD`, `I_STR`, `I_SRDOPT`, `I_GRDOPT`, `I_PEEK`,
  `I_CANPUT`, `I_ATMARK`, `I_SWROPT`, `I_GWROPT`, `I_SETCLTIME` and
  `I_GETCLTIME`, with `M_ERROR`, `M_HANGUP`, `M_FLUSH`, `M_SETOPTS`,
  `M_SIG` and `M_PCSIG` handled at the head. `I_SETSIG` keeps its
  registrations. Transparent ioctls (`M_COPYIN`, `M_COPYOUT`), file
  descriptor passing, `I_LIST` and multiplexors come next.
- **Numbers:** `getmsg` and `putmsg` are system calls 85 and 86, as in
  System V. `getpmsg` and `putpmsg` are Belka's 246 and 247. The ioctl
  numbers, message types and flags are System V's.
- **The loopback driver** `/dev/strloop` becomes a STREAMS driver: each
  open is a clone, and what is written comes back up, data and
  protocol messages alike. `strpass`, a module that passes everything
  on, and `strup`, which upper-cases data going up, exist to test
  pushing and popping.

## STREAMS multiplexors (2026-11-22)

- **Links:** `I_LINK` and `I_PLINK` take a stream's descriptor and put
  that (lower) stream under the controlling stream's driver, which must
  have `st_muxrinit` and `st_muxwinit`. The lower stream's head is set
  aside, not freed: a queue pair of the driver's lower `qinit`s takes
  its place at the top, in the syncq of the driver's upper pair (a
  driver whose instances share links, as IP will, uses `SQLVL_MODULE`).
  The driver learns of the link from an `M_IOCTL` whose data is a
  `linkblk` (`l_qtop`, its upper write queue or NULL for a persistent
  link; `l_qbot`, its lower write queue; `l_index`, the multiplexor
  id). The id is what the ioctl returns. If the driver refuses, the
  lower stream gets its head back.
- **The lower stream** is held by the link (its file), so its descriptors
  may be closed. While linked it cannot be read, written, plumbed or
  given ioctls (`EINVAL`), and `poll` reports `POLLNVAL`. Only the
  controlling stream itself would make a cycle, since a linked stream
  cannot link.
- **Unlinking:** `I_UNLINK` takes an id, or `MUXID_ALL`, of the
  controlling stream's links; `I_PUNLINK`, on any stream of the same
  driver, undoes persistent ones. The driver is told with an `M_IOCTL`
  of the same command and `linkblk`; a refusal keeps the link. A
  controlling stream's last close unlinks its ordinary links first,
  whatever the driver answers, and persistent ones stay until
  `I_PUNLINK`. The waits for these answers are not interrupted by
  signals, since a link the driver may have taken cannot be abandoned.
- **Testing:** `strmux` (`/dev/strmux`) is a small multiplexing driver
  for `strtest`: links of loopback streams (with modules), selection,
  persistent links, `MUXID_ALL`, and two levels of multiplexing.

## virtio-net and DLPI (2026-11-22)

- **DLPI version 2, style 1, connectionless:** each virtio-net device
  is a STREAMS device, `/dev/vionetN` (N from 0, in attach order); every
  open is a clone stream already attached to that device. The
  primitives are `DL_INFO_REQ`, `DL_BIND_REQ`/`DL_UNBIND_REQ` (the SAP
  is the Ethernet type), `DL_UNITDATA_REQ`/`DL_UNITDATA_IND`,
  `DL_PHYS_ADDR_REQ`, and `DL_PROMISCON_REQ`/`DL_PROMISCOFF_REQ` at the
  `DL_PROMISC_SAP` and `DL_PROMISC_PHYS` levels; others get
  `DL_ERROR_ACK` (`DL_ATTACH_REQ` with `DL_OUTSTATE`, the rest
  `DL_BADPRIM` or `DL_UNSUPPORTED`). The structures, values and
  `<sys/dlpi.h>` are the DLPI ABI's, with 32-bit fields.
- **Addresses** are the six-byte station address followed by the
  two-byte SAP in host order (`dl_sap_length` -2). A `DL_UNITDATA_REQ`
  may give six bytes, for the stream's own SAP. Frames for another
  station reach only `DL_PROMISC_PHYS` streams; broadcast and multicast
  frames reach every bound stream of their type. Frames of 802.3 length
  type are not delivered yet.
- **The device:** `VIRTIO_F_VERSION_1` with `VIRTIO_NET_F_MAC` and
  `VIRTIO_NET_F_STATUS`; no offloads, no mergeable buffers, no control
  queue. Receive buffers are 2 KB, posted at attach. Completions run in
  the queues' interrupt threads: received frames are handed to a
  kernel thread per device (`vionetN`), which copies each into a
  message for every stream that wants it (`put` into the stream's
  driver read queue), and reposts the buffer. A frame that finds the
  stream full is dropped. Transmission copies the frame into one
  buffer and queues it without waiting (`vq_trysubmit`); a full ring
  drops it.
- **STREAMS devices are registered at attach** (`strdev_register`), and
  devfs makes a clone node for each. The device's unit is in the top
  eight bits of a stream's minor number.
- **Tests:** the self-test boot has a virtio-net device on QEMU's
  user-mode network, with a fixed station address. `nettest` binds the
  ARP type, asks QEMU's gateway (10.0.2.2) for its address, and checks
  the reply and the DLPI state machine.
- **Superseded in part (2026-11-24):** the DLPI provider is now shared
  by every Ethernet driver (`net/dlether.c`); see "The Ethernet DLPI
  provider, and Intel's 82574" below. What it does is unchanged.

## ARP and IPv4 (2026-11-22)

- **IP is a multiplexing STREAMS driver, `/dev/ip`,** one perimeter for
  all its streams (`SQLVL_MODULE`), with ARP inside it (`netinet/arp.c`)
  rather than a module of its own. Its lower streams are DLPI streams:
  two per interface, one that IP binds to the IPv4 type and one to ARP,
  both linked with `I_PLINK` and then named with `IP_IFATTACH` (Belka's
  ioctls, `<sys/ipconf.h>`, through `I_STR`, superuser only). IP asks
  each for its station address and binds it, and answers the
  `IP_IFATTACH` when both binds are acknowledged. Unlinking one detaches
  the interface. `lo0`, 127.0.0.1/8, is always there.
- **Configuration:** `IP_IFADDR` gives an interface its address and
  mask (and a route to its subnet), `IP_ROUTEADD` and `IP_ROUTEDEL` add
  and remove routes (the longest prefix wins), and `IP_IFLIST`,
  `IP_ROUTELIST` and `IP_ARPLIST` report the tables. The socket ioctls
  (`SIOCSIFADDR` and the rest) will be built on these.
- **The upper interface is datagrams:** an upper stream binds a protocol
  number (`IP_BINDPROTO`) and then writes whole IPv4 datagrams as
  `M_DATA`; IP fills in the version, length, identification, checksum,
  TTL if zero, and the source if it is 0.0.0.0, routes the datagram,
  and resolves the next hop. An upper stream reads in message-discard
  mode (`M_SETOPTS` at open), one datagram per read. Received datagrams for us are delivered,
  header and all, to every upper stream bound to their protocol: the
  transports (UDP, TCP) will be drivers with an IP stream linked below
  them, and a raw stream is what raw sockets will use. TPI is spoken by
  the transports, not by IP.
- **What IP does itself:** checks headers and checksums, answers ICMP
  echo requests and sends protocol-unreachable for a protocol no stream
  has bound; local addresses are delivered without the network. It does
  not forward, fragment or reassemble yet: a datagram larger than the
  interface's MTU is refused, and fragments are dropped. (Superseded:
  forwarding and fragmenting came after; see "IP forwarding". Fragments
  for us were still dropped; see "IP reassembly" for after.)
- **ARP** (RFC 826) keeps a cache per interface: an unresolved next hop
  holds up to three datagrams, and the request is sent again each second
  up to three times, after which they are dropped. Entries last twenty
  minutes. Requests for our address are answered, and senders already in
  the cache or asking for us are recorded. Timers run with `qtimeout` in
  IP's perimeter.
- **Testing:** `iptest` links `vionet0` under `/dev/ip`, configures
  10.0.2.15/24 with QEMU's gateway as the default route, and pings the
  gateway, its own address and 127.0.0.1 through a raw ICMP stream.

## UDP and sockets over TPI (2026-11-23)

- **UDP is a multiplexing STREAMS driver, `/dev/udp`** (`netinet/udp.c`),
  one perimeter for all its streams, like IP. Its one lower stream is an
  IP stream, linked with `I_PLINK` by the superuser (a second is
  `EBUSY`); UDP then binds it to protocol 17 with an `IP_BINDPROTO` of
  its own, under `kcred`. Nothing plumbs it at boot yet: `udptest` does,
  and takes it apart again, until there is a start-up program for the
  network.
- **The upper side is TPI, connectionless** (`<sys/tihdr.h>`, the
  messages and numbers of the System V interface, fields 32 bits wide):
  `T_INFO_REQ`, `T_BIND_REQ` (no address, or port 0, picks a free port
  from 49152 up; below 1024 needs a superuser opener), `T_UNBIND_REQ`,
  `T_UNITDATA_REQ` out and `T_UNITDATA_IND` in, with `sockaddr_in`
  addresses. `T_CONN_REQ` and `T_DISCON_REQ` name and forget a peer, as
  connected UDP sockets need: the peer is where `M_DATA` (a `write`)
  goes, and the only source heard from. They are answered by `T_OK_ACK`
  alone; there is no `T_CONN_CON`. Options (`T_OPTMGMT_REQ`) are not
  supported yet.
- **The division of work with IP:** UDP sends its datagrams with an IP
  header whose source may be 0.0.0.0, and IP, once it has chosen the
  source, computes the UDP checksum, which covers it (for every UDP
  datagram an upper stream sends, so a raw stream's own is replaced).
  UDP checks the checksums of what arrives, delivers each datagram to
  the most specific endpoint (connected, then bound to the address, then
  to any), a broadcast to all that match, and hands a datagram nobody
  takes back to IP in an `M_CTL` (`struct ip_ctl`, `IPCTL_UNREACH`), for
  IP to answer with ICMP port unreachable unless it was a broadcast.
  Binding a specific address is not checked against the interfaces yet.
- **Sockets are the socket layer's own vnodes over a stream**
  (`kern/sock_tpi.c`): `socket(AF_INET, SOCK_DGRAM)` opens a `/dev/udp`
  stream inside the kernel (`str_kopen`), and `bind`, `connect`,
  `sendto` and `recvfrom` become TPI messages on it. Requests are one at
  a time per socket, and each waits for its acknowledgement, the one
  high priority message at the head (one left behind by a signal is
  discarded before the next request). Data is the head's ordinary
  messages, which the socket layer takes whole (`str_kgetmsg`), without
  the head's reader lock, so a thread waiting for data does not hold up
  another's `bind`. A datagram is read once: what does not fit is
  discarded (`MSG_TRUNC` gives its whole length), and `MSG_PEEK` copies
  without taking it. An unbound socket is bound to a free port by its
  first `sendto` or `connect`; `connect` to `AF_UNSPEC` disconnects; the
  address 0.0.0.0 to send or connect to means this host (127.0.0.1).
  `read`, `write` and `poll` work on the socket as on the stream.
- **New system calls** (Belka's numbers): `sendto` 248, `recvfrom` 249,
  `getsockname` 250 and `getpeername` 251. `send` and `recv` remain, and
  for a local stream socket the address is refused (`EISCONN`) or empty.
  `getsockname` gives a bound local socket its path.
- **Testing:** `udptest` plumbs UDP over IP, speaks TPI to a `/dev/udp`
  stream directly, and exercises the sockets over the loopback,
  including port unreachable as seen on a raw ICMP stream (which also
  shows the checksums IP computes are the ones UDP accepts).

## TCP and stream sockets over TPI (2026-11-23)

- **TCP is a multiplexing STREAMS driver, `/dev/tcp`** (`netinet/tcp.c`),
  one perimeter for all its streams and its timer, plumbed as UDP is:
  one IP stream linked by the superuser, bound to protocol 6. The timer
  is a tick every 100 ms (`qtimeout` on the lower stream), which counts
  down each connection's retransmission and TIME_WAIT timers and times
  round trips. Unlinking the IP stream ends every connection
  (`ENETDOWN`).
- **The upper side is TPI, connection-oriented with orderly release**
  (`T_COTS_ORD`). `T_BIND_REQ` with a `CONIND_number` listens.
  `T_CONN_REQ` is answered by `T_OK_ACK` and then `T_CONN_CON` or
  `T_DISCON_IND`. A listener's connections are indicated by `T_CONN_IND`
  once their handshake is done, and `T_CONN_RES` gives one to another
  stream, named by the `ACCEPTOR_id` from that stream's
  `T_CAPABILITY_ACK`. `T_CAPABILITY_REQ`/`ACK` and `T_ADDR_REQ`/`ACK`
  are Belka's as Solaris numbers them. Data goes down as `M_DATA` or
  `T_DATA_REQ` and comes up as `M_DATA`; `T_ORDREL_REQ` and
  `T_ORDREL_IND` are the FINs; `T_DISCON_REQ` aborts (a reset), and
  `T_DISCON_IND` gives the reason as an errno.
- **The protocol** (RFC 9293): the whole state machine, the MSS option,
  retransmission with RFC 6298's timer (at least 200 ms, at most 60 s,
  doubling, twelve tries, six for a SYN), slow start and congestion
  avoidance, window probes on a closed window, challenge ACKs for an
  in-window SYN (RFC 5961), and TIME_WAIT of 60 s. Windows are at most
  64 KB (no scaling); the send buffer is 64 KB. A connection's own
  address may be left to IP, which fills in the source and computes
  the checksum as for UDP; TCP learns it from the first segment back.
  Not yet: window scaling, timestamps, SACK, fast retransmit, queueing
  out-of-order segments (they are dropped and acknowledged), Nagle's
  algorithm, delayed ACKs, urgent data, keep-alives, options, ICMP
  errors, and RFC 6528 initial sequence numbers. (Superseded, but for
  timestamps, SACK and urgent data: see
  [TCP: sequence numbers, congestion, windows and the path MTU](#tcp-sequence-numbers-congestion-windows-and-the-path-mtu-2026-11-24).)
- **Closing a stream closes as a socket does:** with a FIN, finished by
  the connection as an orphan, or with a reset if data the reader never
  took was waiting (in TCP or at the stream head, which TCP looks at in
  its close, the head's syncq claimed with its own). An orphan in
  FIN_WAIT_2 waits at most 60 s. Binding is as with `SO_REUSEADDR`: a
  port is held only by a listener or a bound socket not yet used, so a
  server may bind again over its old connections. (Superseded: binding
  over connections now takes `SO_REUSEADDR`; see "Socket options, and
  connecting without waiting".)
- **Stream sockets** (`kern/sock_tpi.c`): `listen` binds again with the
  backlog; `accept` takes a `T_CONN_IND`, opens a new `/dev/tcp`
  stream, and answers with `T_CONN_RES` (a connection reset before then
  is passed over); `connect` waits for the connection, even on a
  non-blocking socket, until there is a way to wait for it that `poll`
  can see (superseded: see "Socket options, and connecting without
  waiting"); `send` writes 16 KB messages under the stream's flow control;
  `recv` takes what is there, putting back what does not fit, one reader
  at a time (`ts_rdlock`). The end of the peer's data reads as 0, a
  reset as `ECONNRESET` once and then 0. `shutdown` (Belka's system
  call 252) sends `T_ORDREL_REQ` for `SHUT_WR`; writing after it is
  `EPIPE` and `SIGPIPE`. A local socket's ends have no `shutdown` yet.
  `getsockname` asks TCP (`T_ADDR_REQ`), since IP chose the address.
- **Testing:** `tcptest` plumbs TCP over IP, speaks TPI to `/dev/tcp`
  directly, and over the loopback checks listening and binding,
  connect and accept, a mebibyte each way between two processes,
  closed windows holding a writer off, a SYN dropped by a full backlog
  and sent again, orderly release, a refused connection and a reset.
  The loopback loses nothing else, so retransmission of data is not
  yet exercised.

## The network at boot (2026-11-23)

- **`netcfg`** (`usr/sbin/netcfg`, `/sbin/netcfg`) is Belka's own
  plumbing and configuration program, over STREAMS links and the
  `/dev/ip` ioctls: `plumb` links an IP stream under UDP and TCP
  (persistently; one already linked is left), `attach` makes an
  interface of a DLPI device (linked twice under IP, then
  `IP_IFATTACH`), `addr` and `route` configure it, and `show` lists
  interfaces, routes and the ARP cache. It is not BSD's `ifconfig` or
  `route`, whose socket ioctls Belka does not have yet; those can come
  later, built on the same ioctls.
- **`/etc/rc.d/network`** runs it at boot, before `NETWORKING`: `plumb`
  always (with `network=YES`, the default), then each interface in
  `net_interfaces` whose device exists, with its `ifaddr_<name>`, and
  the default route through `defaultroute`. A missing device is passed
  over, a failure is an error. There is no DHCP client (superseded: see
  [DHCP](#dhcp-2026-11-23)): the shipped
  `/etc/rc.conf` sets up QEMU's user-mode network (`vionet0`,
  10.0.2.15/24, gateway 10.0.2.2), and the normal and test boots now
  have the virtio-net device (`QEMU_ROOT_FLAGS`). The kernel self-test
  boot does not run `rc`; its tests plumb what they use themselves.
- **Testing:** `boottest` checks that the boot configured `vionet0`
  and the default route, pings the gateway, uses TCP and UDP sockets
  over the loopback, and runs `netcfg show`.

## Socket options, and connecting without waiting (2026-11-23)

- **`setsockopt` and `getsockopt` are Belka's system calls 253 and
  254.** Levels and names are numbered as Linux numbers them, which is
  what mlibc's headers already say: `SOL_SOCKET` 1, `SO_REUSEADDR` 2,
  and so on; `TCP_NODELAY` 1, `TCP_MAXSEG` 2, `TCP_KEEPIDLE` 4,
  `TCP_KEEPINTVL` 5 and `TCP_KEEPCNT` 6 (`<netinet/tcp.h>`). An int
  option takes at least an int (`EINVAL` if shorter); `getsockopt` copies
  at most the caller's length and sets it to what it copied. An unknown
  option, or one only to be read, is `ENOPROTOOPT`; a value the option
  will not take is `EINVAL`. On anything but a socket, `ENOTSOCK`.
- **The provider has a socket's options, by `T_OPTMGMT_REQ`.** The
  socket layer sends one option at a time: `T_NEGOTIATE` with the value
  to set it, `T_CURRENT` with none to read it. The options follow the
  request as XTI lays them out, a `struct t_opthdr` (length, level,
  name, status) and the value, each at a multiple of 4 bytes; the
  acknowledgement has each option back with its value and status
  (`T_SUCCESS`, `T_FAILURE`, `T_READONLY`, `T_NOTSUPPORT`), and its
  `MGMT_flags` is the worst of them. The levels and names are the
  sockets' own rather than XTI's. Other flags (`T_CHECK`, `T_DEFAULT`)
  are `TBADFLAG`. `netinet/tpi_opt.c` takes a request apart and builds
  the acknowledgement for UDP and TCP, each with its own function for
  one option. `SO_TYPE`, `SO_ERROR` and `SO_ACCEPTCONN` are the socket
  layer's, not the provider's.
- **TCP's options** are kept per stream until it binds and in its
  connection's state after; a listener's connections take the
  listener's, and the stream that accepts one takes them from it.
  `SO_REUSEADDR` now decides binding over connections: without it, any
  connection on the port (in TIME_WAIT, say) makes the bind
  `EADDRINUSE`; with it, only a listener or another bound socket does.
  `SO_KEEPALIVE` probes a connection with nothing in flight that has been
  idle `TCP_KEEPIDLE` seconds (7200 by default), every `TCP_KEEPINTVL`
  (75), with a segment just behind the window that the peer must answer;
  `TCP_KEEPCNT` (8) unanswered drop it with `ETIMEDOUT`. `SO_RCVBUF` is
  the receive window, 2 KB to 64 KB (a smaller one takes back no window
  already offered); `SO_SNDBUF` the send buffer, 2 KB to 256 KB.
  `SO_LINGER` with a time of 0 makes close a reset; a longer time is kept
  but not waited for, close never blocking. `TCP_NODELAY` is kept and
  reported, but there is no Nagle's algorithm for it to turn off.
  `TCP_MAXSEG` reads the peer's MSS (536 until it says).
- **UDP's options:** `SO_REUSEADDR` lets sockets share a port when both
  have it (a datagram goes to the most specific endpoint, a broadcast to
  each); `SO_BROADCAST` is needed to send to or connect to
  255.255.255.255 (`EACCES` without it); `SO_RCVBUF` is the stream
  head's high-water mark, set by `M_SETOPTS`, so datagrams past it are
  dropped (64 KB by default, which UDP now sets when its stream opens:
  the head's 5 KB was too little); `SO_SNDBUF` is only kept. A
  directed broadcast is not yet recognised as one.
- **A non-blocking connect returns `EINPROGRESS`** (or finishes at once:
  0, or the refusal). The socket is writable when the connection is
  made or has failed; `SO_ERROR` then gives the failure, once, and a
  second `connect` gives `EALREADY` while it goes on, `EISCONN` once
  made, and the failure (once) if it failed. A blocking connect a signal
  interrupts goes on in the same way. A send or receive also gives a
  pending error first.
- **`poll` sees a socket's state, not just its stream head's.** The
  head holds acknowledgements and indications as well as data, so the
  socket corrects what the head says: before it does, it takes any
  `T_CONN_CON`, `T_ORDREL_IND` or `T_DISCON_IND` at the front of the
  head without waiting (and a listener's `T_DISCON_IND` for a connection
  it never had), unless a reader has the stream (`ts_rdlock` is tried,
  not waited for). A connecting socket is neither readable nor writable;
  a listener is readable with a connection waiting and never writable;
  an unconnected stream socket is writable and hung up, as Linux has it;
  the end of the peer's data makes it readable for good; a pending error
  is `POLLERR`; and the head's high-priority messages and bands are not
  the socket's (`POLLPRI` is not reported). A change of state made by a
  reader wakes pollers again.
- **Closing a socket never waits.** A stream's last close waits up to
  15 s for its output to drain; a socket's passes `FNONBLOCK` down, so a
  close behind a peer's shut window returns at once, and the connection
  sends what is left as an orphan (TCP takes what is still on its write
  queue when the stream closes).
- **A local socket** reports `SO_TYPE`, `SO_ERROR` (always 0),
  `SO_ACCEPTCONN` and its fixed 4 KB buffer for `SO_SNDBUF` and
  `SO_RCVBUF`, and takes no options.
- **Not yet:** `SO_RCVTIMEO` and `SO_SNDTIMEO`, `SO_LINGER`'s wait,
  `SO_OOBINLINE`, `SO_DONTROUTE`, the IP level (`IP_TTL`, `IP_TOS`,
  multicast), `SO_RCVLOWAT`, and ICMP errors to sockets. The keep-alive
  timeout is not tested: over the loopback the peer always answers.
  `TCP_KEEPIDLE`, `TCP_KEEPINTVL` and `TCP_KEEPCNT` are extensions, as
  on Linux and the BSDs, which POSIX 2001 programs do not see.
- **Testing:** `tcptest` sends `T_OPTMGMT_REQ` to `/dev/tcp` directly,
  then checks each option through the sockets (defaults, setting, the
  clamped sizes, read-only and unknown options, short and cut-short
  values, `ENOTSOCK`, a local socket's), a listener's options passing to
  its connections, binding with and without `SO_REUSEADDR`, a smaller
  `SO_RCVBUF` holding a writer off sooner, keep-alive probes counted on
  `lo0` with the connection alive after, an abortive close, non-blocking
  connects that succeed and that are refused (`poll`, `SO_ERROR`,
  `connect` again), and what `poll` says in each state. `udptest` checks
  the socket's own options, sharing a port, `SO_BROADCAST`, and
  `SO_RCVBUF` dropping what does not fit.

## IP forwarding (2026-11-23)

- **IP forwards when told to:** `IP_SETFORWARD` (an int, 1 or 0, the
  superuser's) turns it on and off, and `IP_GETFORWARD` returns which
  (both `/dev/ip` ioctls, numbered after `IP_BINDPROTO`). It starts off.
  `netcfg forwarding on`, `off`, or with neither, says; `netcfg show`
  says too. At boot `/etc/rc.d/network` sets it from `ip_forwarding` in
  `rc.conf` (`NO` by default).
- **A datagram not for us is forwarded** (RFC 1812 5.2 and 5.3) by the
  routing table, the longest prefix, with its TTL one less and its
  header checksum made again. It is not forwarded if it came to a link
  broadcast or multicast address (DLPI's `dl_group_address`), if its
  source or destination is a martian (0/8, 127/8, the broadcast,
  multicast and reserved), or if its source is ours. ICMP errors go back
  to the sender: time exceeded for a TTL of 1 or less, host unreachable
  for no route (network unreachable being obsolete), and fragmentation
  needed, with the next hop's MTU (RFC 1191), for one too big that may
  not be fragmented. A datagram that leaves by the interface it came in
  on, from a sender on that interface's subnet, brings the sender a host
  redirect to the better gateway, and is forwarded all the same
  (not when it has IP options, which a source route may be among).
- **ICMP errors** now follow the rules for them (RFC 1122 3.2.2, RFC
  1812 4.3.2.7): none about an ICMP error (an echo request may have
  one), a fragment but the first, or a datagram to or from a broadcast
  or multicast address or from 0.0.0.0. One about a datagram for us
  comes from the address it was sent to; one about a forwarded datagram
  from the address IP chooses toward the sender. They are not rate
  limited yet. (Superseded: see "ICMP errors to the transports".)
- **IP fragments** what is too big for the interface it leaves by, ours
  as well as forwarded (RFC 791): pieces of a multiple of 8 bytes, the
  first with the whole header, the rest with only the options marked to
  be copied; a datagram that may not be fragmented is dropped (a
  forwarded one with the ICMP error above). A fragment is forwarded as
  any datagram is, and fragmented again if need be. Reassembly is still
  to come: fragments for us are dropped. (Superseded: see "IP
  reassembly".) ARP holds at most three
  datagrams for a hop it is resolving, so a datagram of more fragments
  than that to a hop not yet resolved loses the rest.
- **Static routes** are added at boot by `/etc/rc.d/staticroute` (after
  `network`, before `NETWORKING`, when `staticroute` is set, as it is by
  default) from `/etc/routed/static_route.conf`: a route a line,
  destination (`address/length` or `default`) and gateway, `#` to the
  end of a line a comment, each added with `netcfg route add`; a line
  that cannot be added is reported, and the rest are added. The
  directory is where a routing daemon's configuration will go.
  `defaultroute` in `rc.conf` still gives the default route, which DHCP
  will set later.
- **Not yet:** a routing daemon, ICMP redirects taken by a host, the
  router alert and source route options, rate limiting ICMP errors,
  directed broadcasts (a broadcast to one of our subnets is ours, never
  forwarded), multicast forwarding, and a per-interface or counted view
  of what was forwarded.
- **Testing:** the self-test boot has two more virtio-net devices
  (`vionet1` and `vionet2`) on a QEMU hub of their own. `fwdtest`
  attaches `vionet1` under IP as 10.1.0.1/24, with a route to
  10.9.0.0/16 through 10.1.0.3, and plays 10.1.0.2 and 10.1.0.3 through
  raw DLPI streams on `vionet2`, answering IP's ARP requests. It checks
  that nothing is forwarded while forwarding is off; that, on, a
  datagram comes back out to the gateway's station with its TTL one
  less and the sender gets a redirect; time exceeded, host unreachable,
  nothing for a link broadcast or a martian source, and no redirect for
  a sender off the subnet; and that a datagram of ours of 3000 bytes
  goes out as three fragments that make it whole again, and one that
  may not be fragmented goes nowhere. Fragmentation needed is not
  tested, the hub's two links having one MTU. `boottest` checks the
  route a test image adds to `static_route.conf`, and that forwarding is
  off.

## IP reassembly (2026-11-23)

- **Fragments for us are reassembled** (RFC 791 3.2, RFC 815) by
  `netinet/ip_reass.c`, before the datagram goes up as any other does.
  A datagram's fragments wait in a queue of their own, keyed by source,
  destination, protocol and identification, kept in order of offset;
  when the last fragment has set the length and every byte up to it has
  come, the first fragment's header, with the whole length and no
  offset or more-fragments flag, heads the data of all of them, and its
  checksum is made again. Forwarded fragments are not reassembled.
- **What would make a datagram ambiguous drops all of it:** a fragment
  that overlaps one held, unless it is the same one again (which is
  ignored); one past the end the last fragment set, or a last fragment
  that would end before one held; one but the last whose length is not
  a multiple of 8, or of none; and one that would make the datagram
  longer than 65535 bytes. RFC 791 allows overlaps, but no sender makes
  them, and the overlapping attacks on reassembly need them (RFC 5722
  forbids them for IPv6 on those grounds).
- **Bounded:** 32 datagrams at once, 64 fragments to one, and 256 KB
  held in all; a new datagram, or a fragment that would go over, first
  makes way by dropping the queue with the least life left.
- **A queue lives 30 seconds** (`IP_REASSLIFE`), aged by a one-second
  tick: the ARP tick of the interface its first fragment came by
  (`ip_reass_tick`), so that IP needs no timer of its own. A queue that
  dies with its first fragment held sends its sender time exceeded,
  code 1 (RFC 792); one without, nothing. When an interface goes, its
  queues go.
- **Testing:** `fwdtest` sends fragments from the hosts it plays and
  reads the datagrams on a raw stream: three in order make the whole
  datagram; out of order, the first twice, too; one overlapping
  another makes nothing, as does one past 64 KB; and a first fragment
  alone brings time exceeded, code 1, quoting it, after 30 seconds. The
  wait makes `make test` take half a minute longer, so its timeout is
  now 180 seconds.

## ICMP errors to the transports (2026-11-23)

- **ICMP errors IP sends are rate limited** (RFC 1812 4.3.2.8): a bucket
  of 100, filled at 100 a second (`ICMP_ERRBURST`, `ICMP_ERRRATE`),
  shared by every kind, redirects too. Echo replies are not limited.
- **ICMP errors IP receives go up:** destination unreachable, time
  exceeded and parameter problem, with a good checksum, not to a
  broadcast, quoting a datagram of ours (its source one of our
  addresses) with its header and at least the eight bytes after, go to
  the upper streams bound to the quoted datagram's protocol as an
  `M_CTL`, `IPCTL_ICMPERR` (`struct ip_ctl`, which grew `ic_info` for the
  error's second word). Source quench is ignored (RFC 6633), and so,
  for now, are redirects.
- **UDP** gives the error to the endpoint connected to where the quoted
  datagram went, from the port it came from, as a `T_UDERROR_IND`, which
  the socket reports once, on its next call: port and protocol
  unreachable as `ECONNREFUSED`, network unreachable as `ENETUNREACH`,
  the others `EHOSTUNREACH`. An endpoint not connected hears nothing, as
  in the BSDs (RFC 1122 4.1.3.3 leaves it open). Time exceeded,
  parameter problems and need-frag are passed over.
- **TCP** takes an error only if the segment it quotes is still in
  flight on a connection, its sequence number from SND.UNA up to
  SND.MAX, which someone off the path cannot know (RFC 5927 4.1). Port
  or protocol unreachable refuses a connection being made
  (`ECONNREFUSED`, as a reset would); every other error, and any once
  the connection is made, is soft (RFC 1122 4.2.3.9, RFC 5927 4.2): it
  is kept, and given instead of `ETIMEDOUT` if the connection times out
  before anything more is acknowledged. Need-frag is passed over: TCP
  does not set DF, so its segments are fragmented instead; path MTU
  discovery is to come.
- **Testing:** `fwdtest` links UDP and TCP under IP and sends ICMP port
  unreachable quoting what they sent: a connected UDP socket's next
  `recv` fails with `ECONNREFUSED`, once, but not when the quote has
  another port; a TCP connection being made fails with `ECONNREFUSED`,
  but not when the quote has a sequence number never sent. 250
  datagrams with a TTL of 1 draw between 50 and 130 time exceeded.

## Random numbers (2026-11-23)

- **The kernel has a random number generator** (`kern/kern_random.c`):
  the ChaCha20 block function (RFC 8439, written from its description,
  with the original 64-bit counter and nonce), keyed by a 256-bit key
  that is replaced after every request by keystream of its own, so that
  what was given out cannot be found again from the state afterwards.
- **What goes into it:** a pool of 16 words, mixed into the key through
  two ChaCha20 blocks at the next request after anything has been added.
  At boot, before the scheduler starts (`rnd_init`), RDSEED and RDRAND
  when CPUID says the processor has them, and the time stamp counter;
  afterwards, the counter at each device interrupt (`rnd_intr`, which
  skips rather than waits when another processor holds the lock), and
  what is written to `/dev/random` or `/dev/urandom`. Nothing waits for
  more: under QEMU's `max` processor and on any amd64 of the last decade
  RDRAND seeds it at boot. A virtio-rng driver is a possible further
  source.
- **`/dev/random` and `/dev/urandom`** (devfs, the memory devices'
  major, minors 8 and 9, mode 0666) both read it and both add to it
  when written. `getentropy` is POSIX 2024's and is not offered yet
  (superseded: see [getentropy](#getentropy-2026-11-23)).
- **`rnd_lock`** is a spin lock (interrupts add to the pool); keystream
  is made under it 256 bytes at a time, and copied out without it.
- **Testing:** the device self-test checks the block function against
  RFC 8439's test vector (2.3.2) and that draws differ; `boottest` that
  two reads of `/dev/urandom` differ.

## chroot (2026-11-23)

- **`chroot(path)`**, UnixWare's call 61 (`SYS_chroot`), makes a
  directory the process's root: `p_rdir`, which the process structure,
  fork and share groups already carried. Path lookup starts absolute
  paths there, restarts absolute symbolic links there, and stops `..`
  there (and at the system root, for a process whose current directory
  is outside its root). Only the superuser may; the current directory
  stays where it is. Like `chdir`, it is published to a share group
  sharing directories (`PR_SDIR`).
- It is not in POSIX 2001, which dropped it, but it is in the UnixWare
  ABI, and dnscache needs it.

## Name resolution (2026-11-23)

- **The resolver is djbdns' dnscache** (djbdns 1.05, public domain, in
  `contrib/djbdns`), with four of djbdns' tools: `dnsip`, `dnsname`,
  `dnsq` and `dnsqr`. Only those programs and the library sources they
  need are imported; Belka builds them without djbdns' build, choosing
  the variant of each system header itself (`contrib/djbdns/README.belka`
  has the list, and the two changes made: `errno` from `<errno.h>`, and
  `<grp.h>` for `setgroups`).
- **`/etc/rc.d/dnscache`** (after `NETWORKING`, before `DAEMON`, when
  `dnscache` is set, as it is by default) starts dnscache on
  `dnscache_ip` (127.0.0.1), as the user `dnscache` (uid and gid 53),
  chrooted to `/etc/dnscache/root`, with a cache of
  `dnscache_cachesize` bytes, seeded from `/dev/urandom`. Without
  daemontools, the script sets its environment itself, runs it in the
  background deaf to hangups, and keeps its process ID in
  `/var/run/dnscache.pid`. Its log of queries goes to `dnscache_log`
  (`/dev/null`), a fatal error to the console. The clients it serves are
  named under `root/ip/` (`127`: this host), and it starts from the
  servers in `root/servers/@`: the root servers, from IANA's list, or
  with `dnscache_forwardonly` servers that resolve for it, which DHCP
  will set later (superseded: see
  [Name servers from leases](#name-servers-from-leases-2026-11-23)).
- **`/etc/resolv.conf`** names 127.0.0.1, for the C library and djbdns'
  tools; `/etc/hosts` has localhost, and `/etc/services` the common
  services, `domain` among them.
- **mlibc's DNS client is rewritten** (`options/posix/generic/
  lookup.cpp`, for `getaddrinfo`, `gethostbyname` and `getnameinfo`):
  it took a reply's record lengths and compression pointers on trust,
  copying a record's length into a 16-byte address and following
  pointers without bound, used the query ID 123 always, and asked for
  an address's name without reversing it. Now the query's ID comes from
  `/dev/urandom`; a reply is taken only from the server's address and
  port, with the query's ID and question; every name, pointer and
  record is checked against the reply's length, with at most 64
  pointers and 255 bytes a name; an address record must be 4 or 16
  bytes; and the reverse name is the address's bytes, or nibbles, last
  first. It tries twice, 2.5 seconds each. NXDOMAIN is `EAI_NONAME`,
  SERVFAIL or a truncated reply with no answers `EAI_AGAIN`. It still
  asks only the first name server and only over UDP.
- **Testing:** the test image's `servers/@` names 127.0.0.53, where
  `boottest` runs a server of its own, answering for `test.belka`
  (10.20.30.40) and its address's name, and NXDOMAIN for anything else;
  through dnscache, `getaddrinfo`, `getnameinfo`, `dnsip` and `dnsname`
  find them, `nothere.belka` is `EAI_NONAME`, and `localhost.`, which
  dnscache answers itself, is 127.0.0.1. `boottest` also checks that a
  chrooted process sees only its root, and that an ordinary user may
  not chroot.

## getentropy (2026-11-23)

Supersedes the note under [Random numbers](#random-numbers-2026-11-23)
that `getentropy` is not offered.

- **`getentropy(buf, len)`** (POSIX 2024, approved for Belka) is a
  system call, Belka's 255 (`SYS_getentropy`; `NSYSCALL` is now 256),
  as OpenBSD made it rather than a read of `/dev/urandom`: it needs no
  file, so it works in a chroot without `/dev` and with every
  descriptor in use. It fills `buf` from the kernel generator
  (`rnd_get`), at most `GETENTROPY_MAX` (256) bytes, else `EINVAL`; a
  bad buffer is `EFAULT`. It never blocks: the generator is seeded
  before the first process runs.
- **mlibc** already had `getentropy` in `<unistd.h>` and
  `GETENTROPY_MAX` in `<limits.h>`; Belka's sysdeps add `GetEntropy`.
  `abicheck` checks `GETENTROPY_MAX` against `<sys/random.h>`.
- **Testing:** `boottest`, inside a chroot with no `/dev`: two 256-byte
  draws differ, 257 bytes is `EINVAL`, a bad pointer `EFAULT`, zero
  bytes succeeds.

## DHCP (2026-11-23)

Supersedes "There is no DHCP client" under
[The network at boot](#the-network-at-boot-2026-11-23).

- **dhcpcd 10.5.2** (`contrib/dhcpcd`, BSD 2-clause), NetBSD's DHCP
  client, is `/sbin/dhcpcd`: the IPv4 client only (DHCP and ARP
  address probing; no IPv6, IPv4LL, authentication or privilege
  separation), built without its configure script or Makefiles. The
  sources are the upstream release, which NetBSD carries unchanged; its
  generated option table and manual pages are NetBSD's. OpenBSD has
  removed `dhclient` and its successor, `dhcpleased`, needs libevent,
  imsg and routing sockets. What changed is in
  `contrib/dhcpcd/README.belka`, each under `__belka__`.
- **Belka's back ends** (`usr/sbin/dhcpcd`): interfaces, addresses and
  routes by the `/dev/ip` ioctls (`if-belka.c`); and in place of a BPF
  device, a DLPI stream of dhcpcd's own on `/dev/<interface>`, bound to
  IPv4 or ARP, which puts an Ethernet header back on each frame and
  runs dhcpcd's BPF programs over it in user space, checked when set
  (`bpf-belka.c`). The link stream sees every reply before and after
  the address is set, so it stays open in every state; unicast renewals
  go by an ordinary UDP socket on port 68, whose own reads are dropped
  (and which keeps IP from answering the server with port
  unreachable). There is no routing socket: dhcpcd reads the routes
  again whenever it builds them. `arc4random` is `getentropy`.
- **At boot:** `ifaddr_<name>="DHCP"` in `/etc/rc.conf` leaves the
  interface without an address in `rc.d/network`, and `rc.d/dhcpcd`
  (before `NETWORKING`, after `network`; `staticroute` after it) runs
  one manager (`-M`) for all such interfaces with `/etc/dhcpcd.conf`,
  waiting up to `dhcpcd_timeout` (30) seconds for a lease before going
  on in the background. No hook script runs: names stay dnscache's
  (superseded: see
  [Name servers from leases](#name-servers-from-leases-2026-11-23)).
  The shipped `/etc/rc.conf` now leases `vionet0` from QEMU's DHCP
  server, which gives the address and route it had statically.
- **`IP_IFADDR` with address 0** (and mask 0) takes an interface's
  address away: its routes, ARP cache and reassembly queues go with it,
  and it is no longer up. dhcpcd's back end clears an address only if
  it is still the one being dropped, as each interface has one.
- **`SO_PEERCRED`** (Linux's 17, `struct ucred`: pid, effective uid and
  gid) on local stream sockets: a pair gives its maker, a client the
  listener as it was at `listen()`, an accepted socket the client as it
  was at `connect()`; unconnected, `ENOTCONN`. dhcpcd's control socket
  uses it to tell root from others.
- **`MSG_WAITALL`** on local stream sockets: reads go on until the
  request is filled, the peer closes, a signal comes, or the urgent
  mark. TCP sockets do not take it yet (superseded: see
  [Name servers from leases](#name-servers-from-leases-2026-11-23)).
- **`sendmsg` and `recvmsg`** (mlibc's Belka sysdeps) are `sendto` and
  `recvfrom`, the pieces gathered into one buffer or scattered from it
  so that a datagram stays whole. Sending ancillary data is
  `EOPNOTSUPP`; none is received (`msg_controllen` 0, `msg_flags` 0).
- **Testing:** `boottest` checks the lease through the existing
  network checks (the address, the default route, a ping), then that
  dhcpcd is running with its lease and DUID kept, `dhcpcd -U` dumps the
  lease over its control socket, `-k` releases it (address and routes
  gone) and `-n` gets it again; and `SO_PEERCRED` across a socket pair
  and a connection between root and an ordinary user. `libctest` checks
  `sendmsg`/`recvmsg` over several pieces and `MSG_WAITALL`.

## Name servers from leases (2026-11-23)

Supersedes, in [Name resolution](#name-resolution-2026-11-23), that
DHCP would set dnscache's servers later, and in
[DHCP](#dhcp-2026-11-23), that no hook script runs and that TCP sockets
do not take `MSG_WAITALL`.

- **dhcpcd's hook** is Belka's own, `/libexec/dhcpcd-run-hooks`
  (superseded: `/usr/libexec`; see
  [The file system hierarchy](#the-file-system-hierarchy-2026-11-23)) (a
  shell script, from `usr/sbin/dhcpcd`). It keeps the name servers a
  lease offers in `/var/db/dhcpcd/<interface>.dns`, one to a line, and
  removes the file when the lease goes (expiry, release, stop). It does
  nothing else: dhcpcd sets the address, routes and host name itself,
  and `/etc/resolv.conf` keeps naming dnscache.
- **`dnscache_forwarders`** (in `rc.conf`, replacing
  `dnscache_forwardonly`) says whom dnscache forwards to: empty (the
  default), nobody, and it resolves from the root servers; a list of
  addresses; or `DHCP`, the servers the leases offer (the roots while
  there are none). `rc.d/dnscache` writes `root/servers/@` at each
  start, from those or from the root servers' list, now
  `/etc/dnscache/roots`, and sets `FORWARDONLY` when it forwards. With
  `DHCP`, the hook starts dnscache again when a lease's servers change.
- **No `#!`:** Belka's kernel does not run scripts; mlibc's
  PATH-searching `exec` calls give one to `/bin/sh`. dhcpcd runs its
  hook by `execve`, so Belka's change to it does the same on `ENOEXEC`.
- **`MSG_WAITALL` on TCP sockets:** a read goes on waiting after the
  first data until the request is filled, the peer's data ends, it
  disconnects, or a signal comes. UDP sockets take the flag and ignore
  it.
- **`netcfg addr <interface> none`** takes an interface's address away
  (`IP_IFADDR` with address 0), and every route by it.
- **Testing:** `boottest` checks that the hook kept QEMU's name server
  (10.0.2.3) at boot, dropped it on a release and kept it again on the
  rebind; then, with `dnscache_forwarders="DHCP"`, that the hook told of
  a lease naming 127.0.0.54 starts dnscache forwarding there and names
  resolve through a fake server on that address alone, the roots being
  gone; and that `netcfg addr vionet0 none` takes the address and routes
  away. `tcptest` checks `MSG_WAITALL` across two writes 100 ms apart
  and at the end of the peer's data.

## The file system hierarchy (2026-11-23)

The contract is [hierarchy.md](hierarchy.md); in short:

- **Three kinds of software, kept apart.** The base system is `/usr`
  (programs, `/usr/lib64`, `/usr/libexec`, `/usr/share`), a few static
  programs in `/sbin`, its configuration in `/etc` (as shipped, in
  `/etc/defaults`) and its state in `/var/adm` and `/var/db`; it is
  installed and updated whole, never by the package manager. Software
  for the whole system is under `/opt`, `/etc/opt` and `/var/opt` (its
  logs in `/var/opt/log`, with `/var/log` a link there). A user's own
  is under `/opt/people/USER`, `/etc/opt/people/USER` and
  `/var/opt/people/USER`, apart from the shared prefix's names.
- **Back to the defaults** is removing what is under the three `opt`
  trees and putting `/etc` back from `/etc/defaults`, accounts kept;
  later tools will check the base against a manifest.
- **`/bin` is a link to `usr/bin`.** `/sbin` is real and holds only
  static programs, to start and recover the system when the shared C
  library or `/usr` is damaged: init, sh, mount and umount, halt and
  reboot, netcfg, rcorder, ed.
- **Homes** are `/usr/people/USER` (IRIX's), the superuser's `/adm`.
  `/root` and `/home` go.
- **Libraries stay in `/usr/lib64`.** `/usr/lib` is kept for a 32-bit
  UnixWare personality, whose programs name `/usr/lib/libc.so.1`. The
  base runtime linker looks only in `/usr/lib64`; programs under `/opt`
  use their RUNPATH, so nothing there stands in for a base library.
- **`/tmp` and `/var/run` are tmpfs**, empty at every boot; `/var` and
  `/var/tmp` are kept. `/stand` is reserved for the kernel and boot
  files of a disk installation. One file system holds `/`, `/usr` and
  `/etc`.
- **Not yet done:** the tree has not moved; hierarchy.md lists what
  moves (superseded: see
  [The tree moved](#the-tree-moved-2026-11-24)). The reset and verify tools, the manifest, the account history
  and the package manager are to come.

## The tree moved (2026-11-24)

The root image follows [hierarchy.md](hierarchy.md), whose last section
says what moved and what is still to do:

- `/bin`'s programs are in `/usr/bin`, and `/bin` is a link to it;
  `/sbin` holds init, mount, halt and reboot, netcfg, rcorder, and
  static copies of sh and ed. dhcpcd and its hook moved to `/usr/sbin`
  and `/usr/libexec` (its `SBINDIR`, `LIBEXECDIR` and `LIBDIR` with
  them); its manual pages are given the new path as they are installed.
- Root's home is `/adm`; `useradd`'s default is `/usr/people/NAME`.
- `/var/run` is a tmpfs, as `/tmp` is; `/var/log` links to `/var/opt/log`.
- `/usr/sbin/nologin` is new: the system accounts' shell was
  `/sbin/nologin`, which did not exist.
- `tools/mkroot.sh` sets umask 022, so that the image's directories are
  root's alone whatever the host's umask; they were 0775 under an umask
  of 002.
- **Testing:** `boottest` checks the links, `/sbin`'s own static sh and
  ed, the opt and people directories and their modes, root's home, the
  `/var/run` tmpfs, and nologin; `test-console` checks root's PATH and
  that its login starts in `/adm`; `utiltest` that `useradd -m` makes
  the home in `/usr/people`.

## Raw sockets, and the network tools (2026-11-24)

- **Raw sockets:** `socket(AF_INET, SOCK_RAW, proto)`, the superuser's
  (`EACCES` otherwise), for any protocol 1 to 255. One is an upper
  stream of IP's (`/dev/ip`) bound to its protocol (`IP_BINDPROTO`,
  issued from the kernel by the new `str_kioctl`), in `sock_tpi.c`
  beside the TPI sockets. A send is a whole datagram: a header made
  from the socket's `IP_TTL` (0: IP's default), `IP_TOS` and bound
  address, or with `IP_HDRINCL` (always, for `IPPROTO_RAW`) the
  caller's own, whose protocol must be the socket's unless it is
  `IPPROTO_RAW`. IP fills in the length, identification and checksums,
  UDP's and TCP's included, and the source if it is 0.0.0.0. A receive
  is every datagram of the protocol for this host, header and all, its
  source from the header; `connect` gives a default destination and
  hears only that source; `bind` gives the source of the headers made.
  `IPPROTO_RAW` sockets, and any after `shutdown(SHUT_RD)`, hear
  nothing: IP's new `IP_DEAF` ioctl stops a stream's deliveries.
  `SO_BROADCAST`, `SO_RCVBUF` and `SO_SNDBUF` are kept, the others not
  offered (`ENOPROTOOPT`). `IP_TOS`, `IP_TTL`, `IP_HDRINCL` and
  `SOCK_RAW` take Linux's numbers, as mlibc has them; abicheck checks
  them, `IP_DEAF`, `IPPROTO_ICMP` and `IPPROTO_RAW`.
- **ping** is NetBSD's (`contrib/netbsd/sbin/ping`), in `/usr/bin`,
  set-user-ID root and linked statically. Its BSD ICMP names, `n_long`,
  `IP_MAXPACKET`, `MAXTTL`, `timespecadd` and `SA_NOKERNINFO` come from
  the compat headers (`usr/lib/compat/include/netinet`, `compat.h`),
  over mlibc's with `#include_next`.
- **traceroute** is Belka's own (`usr/bin/traceroute`, MIT), as
  NetBSD's, and its `ifaddrlist.c`, have Lawrence Berkeley Laboratory's
  advertising clause. UDP probes to rising ports, or ICMP echo requests
  (`-I`), go out on an `IPPROTO_RAW` socket with their own TTL; the
  answers come on a raw ICMP socket, and only those quoting one of our
  probes count. Set-user-ID root, it gives that up once both sockets are
  open.
- **whois** is NetBSD's (`contrib/netbsd/usr.bin/whois`), with its own
  default servers.
- **DNS tools:** djbdns' dnsmx, dnstxt, dnsipq, dnstrace (with
  dnstracesort) and dnsfilter join dnsip, dnsname, dnsq and dnsqr.
  `host`, `dig` and `drill` (one script) are Belka's shell scripts over
  `dnsqr` (and `dnsq` for `+norecurse`), with the common forms of BIND's
  host and dig and their output's layout; not BIND's, nor ldns'.
- **xdig** (`usr/bin/xdig`) is the C form of the user's 2011 script,
  over djbdns' library: the domain's level, root domain and zone; a
  quick WHOIS from whois.iana.org along its referrals; the zone's
  records asked for type by type (servers no longer answer `ANY`); what
  Google's, Cloudflare's and Quad9's resolvers have, with the zone's
  serial at each; and where web and mail go, with PTRs and the owners
  of the addresses. `-W` and `-P` leave out WHOIS and the public
  resolvers, which are on the Internet.
- **Scripts:** Belka's kernel runs no `#!` scripts, so `host` and `dig`
  are run by a shell, as the shells and `execvp` do for a file the
  kernel refuses.
- **Testing:** `udptest` checks raw sockets (an echo to the loopback
  and its reply, header and all; the options; a UDP datagram with our
  own header taken by a UDP socket; `IPPROTO_RAW` and a shut read side
  hearing nothing; an ordinary user refused). `boottest` runs ping and
  traceroute (UDP and ICMP) to the loopback and ping to QEMU's gateway,
  as root and as an ordinary user, whois against a server of its own,
  and host, dig, drill, the djbdns tools and `xdig -W -P` against its
  fake root, which now answers test.belka's A, MX and SOA, and no data
  (not NXDOMAIN) for its other types.

## TCP: sequence numbers, congestion, windows and the path MTU (2026-11-24)

Supersedes most of the "Not yet" of
[TCP and stream sockets over TPI](#tcp-and-stream-sockets-over-tpi-2026-11-23).

- **Initial sequence numbers** (RFC 6528): a clock of 4 microseconds
  plus SipHash-2-4 of the addresses and ports, keyed from the random
  generator at the first connection (`kern/subr_siphash.c`, written from
  Aumasson and Bernstein's paper; the self-test checks its vectors).
- **Congestion control** (RFC 5681): the first window is min(4 MSS,
  max(2 MSS, 4380 bytes)); slow start and congestion avoidance grow it
  only for data acknowledged, not for our SYN or FIN. Fast retransmit:
  the third duplicate ACK resends the first segment unacknowledged at
  once. Fast recovery is NewReno's (RFC 6582): the window inflated by a
  segment for each further duplicate, a partial ACK resending the next
  hole, a full ACK ending it at min(ssthresh, flight + MSS); a timeout
  ends it too.
- **Out of order:** segments past `rcv_nxt` are held (64 at most, and
  no more bytes than the window), and joined on when the gap fills; each
  draws a duplicate ACK at once, as does the one that fills a gap.
- **Delayed ACKs:** data in order is acknowledged with our next
  segment, at the second segment that comes, or after 200 ms (two of
  TCP's ticks). **Nagle's algorithm:** less than a segment, and all
  there is, waits while anything is unacknowledged, unless
  `TCP_NODELAY` (which now means something), or it carries the FIN.
- **Window scaling** (RFC 7323 2): every SYN of ours offers a shift of
  3, a listener's SYN-ACK only if the peer offered one; both scale, or
  neither. SYN windows are never scaled. The receive buffer is 128 KB
  by default, 256 KB at most (`SO_RCVBUF`).
- **Path MTU discovery** (RFC 1191): TCP sends with DF. "Fragmentation
  needed" quoting a segment in flight (checked as other ICMP errors)
  lowers the MSS to the next hop's MTU less 40 (the next plateau below
  the quoted length if the router gives none; 296 at least) and sends
  again what is in flight; it is not taken as congestion. IP now tells
  the transport the same, with the link's MTU, when a datagram of ours
  with DF is too big for the interface, rather than dropping it unsaid.
  There is no black-hole detection.
- **Not yet:** timestamps (RFC 7323 3), SACK, and urgent data.
- **Testing:** `fwdtest` plays a TCP peer on the wire to a listener of
  ours: the window scale offered and taken (and its effect both ways),
  or not; three connections' initial sequence numbers not a run of a
  clock; a segment out of order held, then both delivered in order;
  two segments drawing one delayed ACK; small writes held by Nagle,
  and not with `TCP_NODELAY`; three duplicate ACKs bringing the lost
  segment and new data past the first window; and "fragmentation
  needed" at 576 bringing 536-byte segments with DF. `tcptest` checks
  the larger `SO_RCVBUF`.

## SSH and inetd (2026-11-24)

The SSH server and client are Dropbear 2026.94 (`contrib/dropbear`, MIT,
with LibTomCrypt and LibTomMath in the public domain), not OpenSSH. It
is small and self-contained, carries its own cryptography, and needs no
OpenSSL. The programs are installed under OpenSSH's names, so that
scripts and habits find them: `dropbear` is `/usr/sbin/sshd`, `dbclient`
`/usr/bin/ssh`, `dropbearkey` `/usr/bin/ssh-keygen`, and `scp` keeps its
name. `dropbearconvert` keeps its own, as OpenSSH has no such program.
Their options stay Dropbear's. The manual pages go in under both names.

- **Built without configure:** `usr/sbin/dropbear/config.h` is written
  by hand from what mlibc and the compat library offer, and
  `localoptions.h` holds Belka's choices. No source file is changed.
- **Privileges:** Dropbear drops to the user at authentication only
  with `setresgid`, which Belka lacks: the kernel keeps saved IDs, but
  there is no call to set the three at once, and mlibc's falls to
  ENOSYS. The setting is off (`DROPBEAR_SVR_DROP_PRIVS 0`), so the
  server stays root until the session's fork. Unix-domain socket
  forwarding needs the drop, so it is off too. `setresuid` and
  `setresgid` (POSIX 2024) would bring the drop back. Superseded the same
  day: see "setresuid and setresgid" below.
- **Off:** X11 forwarding, the SFTP server, re-execution (no
  `fexecve`), zlib, PAM, lastlog, and the old utmp and wtmp. Sessions
  are recorded in utmpx and wtmpx. The seed comes from `/dev/urandom`.
- **Keys:** the host keys (ed25519 and ecdsa by default; rsa when
  asked, as it is slow to make) are in `/etc/dropbear`, made at the
  first boot by `/etc/rc.d/sshd`.
- **Logins:** `sshd -g` refuses root by password, as OpenSSH's
  `prohibit-password` does. Root may still log in by key.

The inetd is ucspi-tcp 0.88's `tcpserver` (`contrib/ucspi-tcp`, public
domain), not a monolithic inetd. One small process listens per
service, with a connection limit and tcprules' access rules (a cdb
compiled from `/etc/inetd/<name>.rules`). It forks the server with the
connection on its standard input and output, and the remote address in
the environment. `/etc/rc.d/inetd` starts one for each line of
`/etc/inetd.conf` (`name port user program args`) on `inetd_address`.
It passes no ident or name lookups (`-RHl0`) and turns off Nagle (`-D`).
`sshd` runs under it by default (`sshd -i -g`). `sshd_standalone=YES`
runs it as a daemon instead. Only TCP is served: no UDP, RPC or
internal services.

`boottest` checks the host keys and inetd's listener. It then logs in
with ssh by a key ssh-keygen made, runs a command as the user, copies
a file both ways with scp, logs in by password, and is refused with a
wrong key and password. Last, it runs a session on a pseudo-terminal
and checks its record in wtmpx with the client's address.
`make run SSH_PORT=n` forwards a port on the host's loopback to the
guest's port 22.

## setresuid and setresgid (2026-11-24)

Belka now has `setresuid`, `setresgid`, `getresuid` and `getresgid`.
They appeared in HP-UX by 1997, were later taken up by the BSDs and
Linux, and are in POSIX 2024. They are Belka's own calls 256 to 259
(`NSYSCALL` is now 260), and mlibc's generic functions reach them
through the `SetResuid`, `SetResgid`, `GetResuid` and `GetResgid`
sysdeps.

- **setres\*id(r, e, s):** an id of -1 leaves that one as it is. With
  an effective user id of 0, any id may be set. Otherwise, each id
  given must already be one of the three the process has, and every
  id is checked before any changes, so a call either does all of it or
  none (EPERM). An id past the largest is EINVAL. Like the other set
  calls, both publish the change to the share group (`PR_SID`).
- **getres\*id(&r, &e, &s):** copy the three ids out, or EFAULT.

This supersedes the privileges bullet of "SSH and inetd" above.
Dropbear now builds with `DROPBEAR_SVR_DROP_PRIVS`, so the server
gives up root once a user is authenticated. Unix-domain socket
forwarding is back. The server keeps group `utmp` (gid 45, new in
`/etc/group`) as its saved group, and raises it again to write the
logout's record. `/var/adm/utmpx` and `wtmpx` are made group `utmp`,
mode 0664, on the image.

`credtest` checks the calls as the superuser and as the user. It sets
each id alone and all three at once, keeps a saved group for a later
`setegid`, and takes back a saved user id 0. It also checks EPERM,
EINVAL and EFAULT. `boottest` checks that the shell's parent, sshd,
runs as the user in an SSH session, and that wtmpx gets the logout's
record as well as the login's.

## The Ethernet DLPI provider, and Intel's 82574 (2026-11-24)

The DLPI provider that was vionet's (see "virtio-net and DLPI") is now
shared by every Ethernet driver, in `net/dlether.c` with
`<sys/dlether.h>`. A driver fills in a `struct dlether` with its name,
station address and transmit routine, registers it with
`dlether_register`, and gives each received frame to `dlether_input`.
The primitives, the state machine and the per-stream filtering are as
they were. A stream's open finds its device with `strdev_priv`, by
major number and unit, and each driver keeps its own major
(`DEV_VIONET_MAJOR` 9, `DEV_E1000G_MAJOR` 13). What is new:

- **`de_promisc`:** an optional hook, called as the first stream turns
  `DL_PROMISC_PHYS` on or the last one turns it off (or closes). Hardware
  that filters unicast frames itself needs it. QEMU's virtio-net takes
  every frame, which had hidden the need.
- **Frames are built by the provider** (header, data, padding to 60
  bytes) and handed to the driver whole. vionet copies them after its
  virtio header.

**e1000g** (`dev/pci/e1000g.c`, `dev/pci/e1000reg.h`) drives Intel's
82574, which QEMU emulates as `e1000e`. It was written from Intel's
public datasheet, and named as illumos names the family. The first
target was to be the older 82540EM (QEMU's `e1000`), but that part has
only INTx interrupts. Belka routes PCI interrupts by MSI-X alone, and
can't map an INTx line to its GSI without the ACPI `_PRT`, for which it
has no AML interpreter. The 82574 has the same register model and
descriptors, with MSI-X. (Superseded 2026-11-25: with uACPI, the
82540EM is driven by INTx too; see "ACPI through uACPI: INTx, the
82540EM, and power-off".)

- **Rings:** one receive and one transmit ring of 128 legacy
  descriptors, each with its own 2048-byte buffer, two to a page, so
  each buffer is physically one piece. Frames are copied in and out.
  The device strips the CRC and pads short frames.
- **Interrupts:** every cause goes to MSI-X vector 0 (IVAR). The
  handler takes the causes from ICR and wakes the device's thread. The
  thread drains the receive ring, reclaims transmit slots, and reports
  link changes. The transmit routine reclaims too, when the ring runs
  short.
- **Filtering:** broadcast and every multicast frame are taken (BAM,
  MPE), as DL_ENABMULTI_REQ is not supported. Unicast is the station's
  own unless a stream is promiscuous (UPE).
- **Station address:** RAL0/RAH0 as the device loads them from its NVM
  at reset.
- **Not yet:** checksum offload, jumbo frames, MSI or INTx (for the
  8254x and the I217–I219), setting up the PHY (it relies on the
  PHY's own autonegotiation), and statistics.

**Testing:** the self-test boot puts an `e1000e` on the hub with
vionet1 and vionet2. `e1000test` checks the station address in
DL_INFO_ACK and DL_PHYS_ADDR_ACK. It sends frames of 1 to 1500 bytes
each way to vionet2 (short ones padded with zeros), and a broadcast.
It checks that a frame for another station is filtered out unless the
stream is promiscuous. It sends 300 frames each way, more than a ring
holds, in order. Then it puts e1000g0 under IP as 10.4.0.1/24 and plays
10.4.0.2 on vionet2: a UDP datagram goes out after IP's ARP request is
answered, and one comes in to a socket.

## NVMe and AHCI disks, and MSI (2026-11-25)

Belka could only find its disks through virtio-blk, so it could not
reach a root file system on a real machine, or under a hypervisor that
does not offer virtio. It now drives NVMe and AHCI (SATA)
controllers, the disks of nearly every machine of the last decade.
Both were written from their public specifications (NVM Express 1.4;
AHCI 1.3.1 and the ATA command set). Both sit under the existing
block-device interface (`<sys/blkdev.h>`): synchronous reads, writes
and flushes, from a thread.

- **nvme** (`dev/pci/nvme.c`, `nvmereg.h`): each namespace with blocks
  is `nvdN`. Attach resets the controller and enables it with an admin
  queue pair. Admin commands are polled, as attach cannot sleep:
  identify the controller, set the number of queues, create one I/O
  queue pair, identify the namespaces (up to four). The I/O queues are
  64 deep, so up to 63 commands can be outstanding from any number of
  threads. Each command has an identifier and a semaphore. The
  completion queue's MSI-X handler records the status and wakes the
  requester. Data is described by PRPs, using a list for more than two
  pages, and each identifier has room for one. Pages are 4 KB (CC.MPS
  0); a controller whose smallest page is larger is refused. A
  transfer is 64 KB at most, or less if MDTS is smaller. A flush is
  sent only if the controller has a volatile write cache. The MSI-X
  vector must be enabled before the completion queue that names it is
  created: a controller refuses an unenabled one.
- **ahci** (`dev/pci/ahci.c`, `ahcireg.h`): each port with an ATA disk
  is `sdN`; ATAPI devices are passed over (q35's CD-ROM, which the ISO
  boots from), as are empty ports. Attach resets the HBA. Each port
  gets one page: its command list, its received-FIS area, and one
  command table with 32 PRDs. FIS receipt is turned on before the
  signature is read, because the signature arrives in the device's
  first register FIS. If no signature comes, the link is reset
  (COMRESET) once. Each port runs one command at a time, in slot 0,
  under a mutex, sleeping until the interrupt: READ and WRITE DMA EXT
  (48-bit LBAs), and FLUSH CACHE EXT. IDENTIFY DEVICE gives the size
  and logical sector size. A task file error stops and restarts the
  port and returns EIO. Only as many ports are used as the register
  BAR maps: ICH9's is 4 KB.
- **MSI:** `pci_msi_establish` gives a device without MSI-X its one
  MSI vector, through the same `intr_establish_msi` that MSI-X uses.
  AHCI uses MSI-X if the HBA has it, else MSI. INTx, which needs the
  ACPI `_PRT`, came later the same day: see "ACPI through uACPI: INTx,
  the 82540EM, and power-off".
- **Not yet:** NCQ and more than one command per AHCI port, more than
  one NVMe I/O queue, timeouts on a command that never completes,
  TRIM/deallocate, hot plug, and port multipliers. Timeouts, with
  partitions and NVMe shutdown, came later the same day: see "GPT
  partitions, command timeouts, and NVMe shutdown".

**Testing:** the self-test boot gives the test disk image to virtio,
NVMe and AHCI, each its own copy (`build/test-disk{,-nvme,-sata}.img`).
The block-device self-tests (single sectors, 64 KB requests, a
request split in two, a buffer whose pages are not physically
adjacent, out-of-range requests, write, read back and flush, and 800
concurrent reads from eight threads) now run on `vd0`, `nvd0` and
`sd0`. The kmem self-test counted every large allocation and expected
none. The NVMe softc is now one that drivers keep, so the test
compares with the count at its start instead. By hand, the boot-test
image boots with its root on NVMe (`root=nvd0`) and on SATA
(`root=sd0`), with vfstab changed to match. boottest then passes
everything except utiltest's checks that name `/dev/vd0` as root.

## ACPI through uACPI: INTx, the 82540EM, and power-off (2026-11-25)

Belka now has an AML interpreter: uACPI 7.0.0 (`sys/external/uacpi`,
MIT, unchanged; `README.belka`). It was chosen over ACPICA for its
size, its licence, and a kernel interface small enough to provide in
one file. Without AML, Belka could not read the `_PRT`, so it could
not route a PCI device's INTx line to its GSI. That left out every
device without MSI, such as the 82540EM, older controllers, and some
bridges. It also could not power the machine off.

- **The glue** (`dev/acpi/acpi_uacpi.c`) provides uACPI's kernel services
  in Belka's terms:
  - memory through `kva_map_phys` (write-back; the firmware's MTRRs
    make device memory uncached) and `kmem`, with the size given to
    frees (`UACPI_SIZED_FREES`);
  - configuration space by bus, device and function;
  - port I/O, which needed `inw` and `outw`;
  - `gethrtime`, `delay` and a spinning stall;
  - `struct sema` for uACPI's one blocking primitive, with a timed wait
    that polls with `cpsema` every tick;
  - spin locks, and `splhi` to disable interrupts;
  - the SCI through `intr_establish`, on its ISA IRQ as the MADT's
    overrides route it;
  - deferred work run in order by one kernel thread, `acpiwork`.

  Waiting for work to complete counts the SCI handlers in flight, then
  waits for the queue to empty.
- **At boot** (`dev/acpi/acpi_namespace.c`, from `configure()` before
  `pci_init()`, in the main thread, which may sleep): load and
  initialize the namespace, select the I/O APIC model (`\_PIC` 1), turn
  on the GPEs, and read the `_PRT` of each PCI root bridge (PNP0A03,
  PNP0A08), with its bus number (`_BBN`). The early table code
  (`dev/acpi/acpi.c`: MADT, FADT reset register) stays, since the
  processors and I/O APICs are needed before uACPI can run.
- **INTx** (`pci_intx_establish`): the pin is swizzled up through
  PCI-to-PCI bridges, `(pin + device) mod 4` at each, until a root
  bus's `_PRT` names it. An entry gives a GSI directly (level, active
  low), or a link device whose current resources (`_CRS`) give the
  interrupt, its trigger and its polarity. The line may be shared:
  each handler says whether its device raised it. A bridge's own
  `_PRT` is not yet consulted.
- **The 82540EM and 82545EM** (QEMU's `e1000`, VMware's) are driven by
  e1000g over INTx. Their differences from the 82574: no IVAR, CTRL_EXT
  bit or TXDCTL bit 22, IPGT 10, no MSI-X causes in IMS, and an ICR
  that a read clears. QEMU's e1000 batches writes to most of its
  registers until it must answer an access. So a write that must take
  effect at once, RCTL (promiscuous mode) or RDT, is followed by a
  read. Without the read, a frame sent right after promiscuous mode
  was turned on was filtered every time.
- **Power-off:** `uadmin(A_SHUTDOWN, AD_POWEROFF)`, with AD_POWEROFF 6
  as in Solaris. `mdboot` tells the firmware (S5's preparation, `_PTS`)
  while interrupts are still on, then enters S5. If ACPI cannot do it,
  it halts. `halt -p` and `/sbin/poweroff` ask for it.

**Testing:** the self-test boot now also has an `e1000` on the hub.
`e1000test` runs its whole suite on each Intel device, the 82574 by
MSI-X and the 82540EM by INTx through the `_PRT`: frames of every
size, filtering and promiscuous mode, bursts, and UDP through IP. The
boot logs show uACPI's tables, its namespace, and the root bridge's
128 routing entries. By hand, an image whose `rc.local` ran
`/sbin/poweroff` shut down, powered off (QEMU exited with status 0),
and left its root file system clean.

## GPT partitions, command timeouts, and NVMe shutdown (2026-11-25)

Three things a real machine's disk needs, after "NVMe and AHCI disks,
and MSI", whose list of what was not yet done this shortens.

- **Partitions: GPT only** (`kern/subr_gpt.c`). Once the drivers have
  attached (`blkdev_scan_partitions`, from `configure()`), each disk's
  GUID partition table is read. The primary is tried first (header in
  sector 1, then its entry array), else the backup (header in the last
  sector), each taken whole: the signature, sizes that make sense, and
  both CRC-32s (`libkern/crc32.c`). Each used entry becomes a block
  device of its own: the disk's name, `p`, and its entry number from 1
  (`nvd0p2`, `sd0p1`). Its sectors are the partition's, range-checked,
  on the disk. MBR partitions, extended partitions and BSD disklabels
  are not read: a standard GPT layout only. Partitions register after
  every disk, so the disks keep their devfs minor numbers, and
  `blkdev_register` counts only names that are a prefix and a number
  when it numbers a new disk. The table says nothing about what a
  partition holds beyond its type GUID, which is printed (EFI system,
  Linux file system and a few others by name). Mounting is by device
  name (`root=nvd0p2`, vfstab), so XFS, when it comes, needs nothing
  more from this layer.
- **Command timeouts** (`blkdev_timeout`, 30 seconds): each command
  arms a callout, which wakes its requester if no completion has come.
  On NVMe the requester then resets the controller. The reset disables
  it, so nothing more is written to memory; fails every request still
  in flight; enables it again; and makes the I/O queues again. An
  mrlock keeps submissions out while this runs. Requests remember the
  reset count when they were sent, so several timeouts lead to one
  reset. A controller that does not come back is dead and fails
  everything. On AHCI the port is stopped, its link reset (COMRESET)
  and started again. The command returns ETIMEDOUT; others in flight
  on NVMe get EIO.
- **NVMe shutdown:** drivers may now register a shutdown hook
  (`shutdown_hook_establish`). uadmin runs the hooks, newest first,
  after the file systems are written back and before `mdboot`, for
  A_REBOOT as well as A_SHUTDOWN. The NVMe hook sends a normal
  shutdown (CC.SHN) and waits for CSTS.SHST to say it is complete. The
  wait is as long as the controller's RTD3E says, at least one second
  and at most ten. The controller is then dead to further commands.

**Testing:** `tools/mkgpt.c`, a host program, writes a GPT into an
image in place: a protective MBR, both headers, both entry arrays.
util-linux's `sfdisk --verify` accepts what it makes. The self-test
boot gets a copy of the test disk (`vd3`) with entries 1, 2 and 4.
The self-tests check:

- each partition's start, size and data through the disk's pattern;
  the range checks; a write landing in the right sector of the disk;
  and no `vd3p3`;
- the backup table, when the self-test has broken the primary header,
  or then the primary entries (it puts them back after);
- CRC-32's check value;
- recovery, on `nvd0` and `sd0` with the timeout cut to a second: a
  completion the driver is told to lose (`blkdev_lose`) times the read
  out, and the next reads work.

A copy whose primary header was broken before boot would not test the
backup: OVMF mends it from the backup first.

By hand, the boot-test image booted as the second partition of a GPT
NVMe disk (`root=nvd0p2`). boottest then passed all but utiltest's
checks that name `/dev/vd0`. At its halt the controller reported its
shutdown complete, and the partition's ext2 came back clean.

## NCQ, and disks of 4 KB sectors (2026-11-25)

- **NCQ** (`dev/pci/ahci.c`): a port now has as many command slots as
  both the HBA (CAP.NCS, with CAP.SNCQ) and the disk (IDENTIFY's queue
  depth, with its NCQ bit) can queue, up to 32, each slot with its own
  command table. Reads and writes are READ and WRITE FPDMA QUEUED: the
  sector count goes in the features and the slot's tag in the count,
  and the command is issued by PxSACT, then PxCI. The handler finishes
  every active slot that neither register still holds. The issue is
  made under `ap_intrlock`, which the handler takes, so that a slot is
  never active before the registers say it is busy. A command that is
  not queued, FLUSH CACHE EXT, takes the port exclusively and waits for
  it to drain, as ATA requires. A disk or HBA without NCQ keeps one
  slot and DMA EXT commands.
- **Errors under NCQ:** a port error aborts every queued command, so
  all are failed. The requester that sees it recovers the port, as on
  a timeout: stopped, the link reset, started. A requester whose
  command went wrong returns only after the port is stopped, so the
  HBA can no longer write its buffer. Failed commands are not yet
  retried, nor is the failing tag found (READ LOG EXT 10h); the block
  layer gets EIO.
- **4 KB sectors:** ext2 assumed 512-byte sectors in two places. It
  read the superblock as sector 2, 1 KB long, which on a disk of 4 KB
  sectors is a size `getblk` refuses. Now the superblock is read from
  whichever sector holds byte 1024, in a buffer of whole sectors, at
  its offset there. And `em_bsects` served both `i_blocks` (always in
  512-byte units, which is ext2's format) and device addressing. It is
  now two fields, `em_bsects` and `em_devsects`. A file system whose
  blocks are smaller than the disk's sectors is refused. GPT
  (`kern/subr_gpt.c`) and the NVMe driver already worked in the disk's
  own sector size.
- **NVMe queues per CPU: not yet.** The original blocker was that all
  MSI-X vectors targeted the bootstrap processor. The default placement
  now spreads vectors under
  [MSI and MSI-X interrupt affinity](#msi-and-msi-x-interrupt-affinity-2026-11-26).
  The driver still uses one I/O queue per controller. (Superseded: see
  [GPT, Home and End, and NVMe queues](#gpt-home-and-end-and-nvme-queues-per-processor-2026-11-29).)

**Testing:** the self-test boot's second NVMe controller has 4 KB
logical blocks (`nvd1`) and a copy of the 4 KB-block ext2 test image.
The ext2 self-tests run on it as on `vd2`, and the host's `e2fsck`
finds it clean afterwards. `sd0` runs 32 deep: 800 concurrent reads
from eight threads take 4 or 5 ticks, against 8 one at a time. The
concurrent test now also flushes 20 times while the readers run, which
on AHCI makes each flush wait for the queue to drain. Recovery from a
lost completion passes as before.

## Realtek RTL8139 Ethernet (2026-11-26)

- Drive QEMU's `rtl8139` in legacy mode through its memory BAR and the
  existing PCI INTx routing. Register each `rtl8139N` with the common
  Ethernet DLPI provider. The register interface follows the
  [Realtek RTL8139C(L) datasheet, revision 1.6](https://people.freebsd.org/~wpaul/RealTek/spec-8139c%28160%29.pdf).
- Allocate a contiguous 32 KiB receive ring and four 2 KiB transmit
  buffers. Add `PA_DMA32` to the page allocator so the requested block
  and any pages reclaimed for it come from below 4 GiB. Keep transmit
  submission nonblocking. The receive worker checks record bounds,
  handles ring wrap, strips the frame check sequence and copies the
  frame before releasing its space to the device.
- Keep the receive acceptance bits fixed and use the DLPI provider's
  destination and per-stream promiscuity checks. QEMU resets receive
  ring pointers on an RCR write, so changing the hardware filter for an
  open stream could discard packets or desynchronize the ring cursor.
  Leave the C+ command register alone after reset: QEMU changes the
  interpretation of the transmit registers on any write to it.
- Use the isolated QEMU hub and the existing Ethernet suite (now
  `ethertest`) to exercise all three PCI NICs against virtio-net. Run
  500 frames each way so the RTL8139 receive test crosses the 32 KiB
  ring boundary, then check ARP and UDP through the guest IPv4 stack.

## Framebuffer console (2026-11-26)

This implements the framebuffer part of the [initial driver set](#drivers).

- Copy the first supported Limine RGB888 mode into bootinfo as physical
  address, dimensions, pitch and channel shifts. Validate the extent
  against the boot memory map. Map it write-combining after the kernel
  has replaced the boot loader's page tables and initialized KVA.
- Mirror console output to the display through the existing print
  lock. The UART supplies the early messages and terminal input.
  Local input was added in
  [PS/2 console keyboard](#ps2-console-keyboard-2026-11-27).
  Missing or unsupported display modes and the `nofb` boot option
  leave the serial console as the sole output.
- Use an 80×24 ASCII grid to match the tty's default dimensions.
  Render the public-domain X.Org Misc Fixed bitmap glyphs, with basic
  ANSI cursor movement and erasure. Scroll the RAM character grid and
  repaint changed cells without reading from display memory. Choose
  2× glyphs on a large enough mode and center the grid in either case.
- Revised 2026-11-28: the grid is now a VT100; see "The console as a
  VT100, and the keyboard's keys".

## MSI and MSI-X interrupt affinity (2026-11-26)

- Assign each PCI message vector an online CPU at attachment. The
  allocator cycles through CPUs with unicast APIC IDs that fit the
  legacy physical MSI address. Start with the first secondary CPU
  when available. Include the bootstrap CPU on wrap and use it on
  uniprocessor boots.
- Route the message to that CPU and bind its interrupt thread to the
  same CPU. Fast handlers execute on the receiving CPU as usual.
  Preserve global vector numbering and the existing INTx routes.
- Keep this placement fixed for the lifetime of a source. Vector
  placement balances the number of assignments. Message rates may
  differ across devices, and the policy does not migrate live vectors
  or set up additional hardware queues.
- A full virtio transmit queue may already have completed descriptors
  awaiting its interrupt thread. Before a nonblocking submit reports
  the queue full, reap those completions under the virtqueue lock.
  This avoids dropping a frame just because completion processing
  has yet to run on the CPU assigned to the queue.
- After exercising disks and network devices, the self-test checks
  assignment counts, hardware delivery, and thread affinity. The
  hardware counters report which CPUs actually received messages.

## PS/2 console keyboard (2026-11-27)

- On IA-PC use the FADT 8042 presence bit on non-reduced hardware before
  touching ports 0x60 and 0x64. Allow `nops2` on the kernel command line
  to bypass initialization.
- Use bounded controller waits and keyboard command acknowledgements.
  Disable the auxiliary port and translation, select native scan set 2,
  and route IRQ 1 through the MADT's ISA mapping. Arm the interrupt
  before opening the first port's clock for input.
- Decode scan codes in the IRQ thread and pass ASCII and navigation
  sequences to the same console line discipline as the UART. The
  initial map is US, with key repeat, modifiers, and software Caps Lock
  and Num Lock. Indicator LEDs and the auxiliary port are deferred.
- Revised 2026-11-28 (detection, set 1, keys, LEDs): see "The console
  as a VT100, and the keyboard's keys".

## The console as a VT100, and the keyboard's keys (2026-11-28)

A review of the framebuffer console and the PS/2 keyboard. With a PS/2
keyboard, the framebuffer can be the whole interface, with no serial
terminal behind it. So it must be the terminal the console claims to
be: `vt100` (`/etc/ttys`, getty, `/etc/profile`).

- **The framebuffer is now a VT100** (`dev/fb/fbcons.c`). It understood
  only cursor motion and erasure. curses on a VT100, which has no
  insert or delete line, scrolls with a scroll region and (reverse)
  index, keeps the cursor with save and restore, shows vi's and less's
  status lines in reverse, and draws boxes with the special graphics
  set; all of that came out wrong. Now:
  - the scroll region (`CSI r`), index, reverse index and next line
    (`ESC D M E`), save and restore (`ESC 7 8`, `CSI s u`), and reset
    (`ESC c`);
  - attributes (`CSI m`: bold, underline, reverse, and the eight ANSI
    colors), and the character sets (`ESC ( 0`, `ESC ) 0` with SO and
    SI). The line pieces are drawn as lines; the rest of the graphics
    set as ASCII stand-ins;
  - insert and delete line and character (`CSI L M @ P`) and erase
    character (`CSI X`), which a VT100 lacks but which cost nothing;
  - private modes: cursor keys (`?1`), autowrap (`?7`) and the cursor
    (`?25`). Others, and OSC strings, are passed over.

  Each cell holds its character and attributes, so a cell is still
  drawn only when it changes. The colors are computed from the mode's
  channel shifts, which `fbcons_init` now takes instead of two packed
  colors.
- **Cursor keys follow the output** (`cons_appcursor`). curses sends
  `ESC [ ? 1 h` and then expects `ESC O A`, not `ESC [ A`. The
  framebuffer, which sees all console output, records the mode for the
  console, and the keyboard asks it. Without this, vi and less on the
  keyboard ignored the arrow keys.
- **More keys:** F1 to F4 send the VT100's `ESC O P` to `S`, and F5 to
  F12 xterm's `ESC [ 15 ~` to `24 ~`. Shift-Tab sends `ESC [ Z`. Home
  and End send `ESC [ H` and `F` (`ESC O` in application mode), but the
  `vt100` entry has no `khome` or `kend`, so curses programs do not know
  them. That is a choice of TERM, not of the keyboard. (Superseded: the
  console is TERM `belka`; see
  [GPT, Home and End, and NVMe queues](#gpt-home-and-end-and-nvme-queues-per-processor-2026-11-29).)
- **Detection:** the keyboard is probed if the FADT's IAPC_BOOT_ARCH
  says there is an 8042, or if the ACPI namespace has a keyboard
  (PNP0303, PNP030B) (`acpi_device_present`). Many machines clear the
  flag while still listing a keyboard.
- **Set 1:** if the keyboard will not take scan set 2 (some firmware's
  USB-keyboard emulations will not), the controller translates
  whatever it sends to set 1, and set 1 is decoded through a table to
  the same set-2 key codes. In set 1, `0xaa` is left Shift's release, so
  only in set 2 is it taken for the keyboard's self-test (a reset).
- **LEDs:** Caps Lock and Num Lock set their LEDs (`ED`). The IRQ thread
  sends them after it has read what was waiting, and decodes anything
  that arrives while it waits for the acknowledgements.

**Testing:** two self-tests run on instances of their own.
`fbcons_selftest` drives a terminal that draws nothing and checks its
grid: wrapping, a scroll region with index and reverse index, insert
and delete of lines and characters, erasure, save and restore,
attributes, both character sets, the modes, and sequences it must pass
over. `pckbd_selftest` feeds scan codes to a decoder of its own, in
both sets: letters, Shift, Caps Lock, Ctrl, the cursor keys in both
modes, function and editing keys, Shift-Tab, the keypad, and Pause.
By hand, under QEMU with its PS/2 keyboard driven through the monitor
(`sendkey`) and the screen read back (`screendump`): a login, vi with
the arrow keys, and a `printf` of reverse, bold, underline, a box and
red all came out right. `test-console` passes as before.

## xHCI and USB keyboards (2026-11-29)

Most machines now have no serial port and no PS/2 keyboard. Their
keyboards are USB, on an xHCI controller, so the console needs USB.
The work was written from the xHCI 1.2, USB 2.0 (chapter 9) and HID
1.11 specifications. For now it covers the root ports and HID boot
keyboards.

- **The controller** (`dev/usb/xhci.c`, `xhcireg.h`). At attach:
  - it is taken from the firmware through the USB legacy support
    capability. It asks for ownership and waits a second for the BIOS
    to let go, then takes it anyway and turns off the SMIs;
  - it is halted, reset, and given the device context array, any
    scratchpad buffers it asks for, a command ring, and one event ring
    on interrupter 0, by MSI-X, MSI or else INTx;
  - every memory structure is a page below 4 GiB (`PA_DMA32`), so a
    controller without 64-bit addressing works the same;
  - rings are one page of 256 TRBs, ending in a link with the cycle
    toggled;
  - the ports are powered, and the devices on them brought up at once,
    in the attaching thread, so that they are all there before the
    self-tests start.
- **Devices:** for each connected root port, the port is reset (USB 2;
  USB 3 ports enable themselves), a slot is enabled, and the device
  addressed with endpoint 0. Its packet size is read from the first 8
  bytes of the device descriptor, and set by Evaluate Context at full
  speed. Then the device descriptor is read, the first configuration
  read and set, and each interface offered to the class drivers. A
  kernel thread per controller does this again at each port status
  change; a device gone has its slot disabled and its events ignored.
- **The device interface** (`dev/usb/usbvar.h`):
  - `usb_control` is a control transfer on endpoint 0, one at a time
    per device, waited for. The status stage's event wakes it, or the
    data stage's on an error.
  - `usb_intr_open` configures an interrupt IN endpoint, with its
    interval converted to the xHCI's form. It keeps four transfers
    queued; on each event the data is copied out, the transfer queued
    again, and the copy given to the class driver.
  - Waits are by `cpsema` and `delay(1)` up to a deadline, as there is
    no timed semaphore, which costs up to a tick per command or control
    transfer at enumeration. A callback must not wait on the
    controller, since the interrupt thread it runs in is the one that
    would deliver the answer. (The polling superseded the same day: see
    [USB mass storage](#usb-mass-storage-and-a-live-usb-stick-2026-11-29).)
- **The keyboard** (`dev/usb/ukbd.c`): a HID boot keyboard (class 3,
  subclass 1, protocol 1), put in the boot protocol with SET_IDLE 0.
  - A key is pressed when it appears in a report; a report of
    ErrorRollOver is ignored. Keys produce what the PS/2 keyboard
    sends, the cursor keys following `cons_appcursor`.
  - USB keyboards do not repeat: a thread per keyboard repeats the
    last key pressed while it is held, after half a second, thirty
    times a second.
  - The same thread sets the Caps Lock and Num Lock LEDs with
    SET_REPORT, a control transfer the report callback cannot wait for.
- **Not yet:** hubs (so not a keyboard behind one, as on many desktops
  and docks), other devices (mice, storage), several event ring
  segments, and anything faster than polling for a command's answer.
  (Hubs superseded the same day: see [USB hubs](#usb-hubs-2026-11-29);
  storage and the polling: see
  [USB mass storage](#usb-mass-storage-and-a-live-usb-stick-2026-11-29).)

**Testing:** the self-test boot has a `qemu-xhci` with a `usb-kbd`.
The self-tests check that the keyboard is found, and run
`ukbd_selftest`, which feeds reports to a keyboard of its own: keys
added while one is held, Shift, Caps Lock, Ctrl, ErrorRollOver, the
cursor keys in both modes, F-keys, the editing keys, the keypad with
and without Num Lock, Shift-Tab, and which key repeats until it is
released. By hand, with QEMU's 8042 taken away (`i8042=off`) so every
key came through xHCI: a login, vi with the arrow keys, and a key held
for 1.5 seconds giving 27 characters.

## USB hubs (2026-11-29)

Most desktop keyboards sit behind a hub: one in a monitor, a dock, or
the keyboard itself. This adds hubs to the xHCI driver, written from
USB 2.0 chapter 11, USB 3.2 chapter 10 and xHCI 1.2 section 4.

- **Devices anywhere in the tree** (`xhci_new_device`). A device is
  brought up the same way on a root port or a hub's port; what differs
  is in its slot context:
  - the route string: its parent's, with its own port number in the
    next four bits (a port above 15 is given as 15, so a hub's ports
    past 15 are not used);
  - the root port it is under;
  - for a low- or full-speed device behind a high-speed hub, that
    hub's slot and port, whose transaction translator carries its
    traffic. Behind a full-speed hub, the device takes the TT its hub
    uses.
  A hub is at most five deep, as USB allows.
- **The hub driver** (`uhub_*` in `xhci.c`, since it needs the slot
  contexts) takes an interface of class 9:
  - a USB 3 hub is told its depth (SET_HUB_DEPTH), and its own
    descriptor read (type 0x2A, else 0x29);
  - its slot is marked a hub, with its number of ports and its TT's
    think time, in the Configure Endpoint that opens its status change
    pipe;
  - each port is powered, and power given its time to settle (the
    descriptor's, and at least 100 ms).
- **Finding devices.** The controller's thread looks at the root ports,
  then at each hub's ports, down the tree. On a hub port it reads the
  status, clears every change bit set, and detaches the device if the
  connection changed or went. A newly connected port is reset, waited
  for up to 500 ms, and the device's speed taken from the status (USB 2
  hubs: low, high, else full; USB 3 hubs: SuperSpeed). A hub gone takes
  its devices with it, the deepest first.
- **Waking the thread.** A hub's status change pipe and the root ports'
  events both wake the thread, but only once until it runs: a flag
  stands for the wakeups that come before it does. Counting each one
  left the thread scanning for seconds after a boot, which was enough
  to upset the scheduler self-test's timing.
- **Not yet:** multiple-TT hubs are used as single-TT ones; a hub's
  overcurrent is cleared, not acted on; nothing is suspended.

**Testing:** the self-test boot has a keyboard on a root port, a
`usb-hub` on another with a keyboard behind it, and a second hub on
that hub with a third keyboard; the self-tests check that all three are
found. QEMU's hubs are full speed, so the transaction translator path
(a slow device behind a high-speed hub) is untested. By hand, through
the QEMU monitor: a hub with a keyboard unplugged (both reported gone),
then a keyboard and a hub with one more plugged in (both found, slots
reused), and typing through the last at a shell.

## FAT: dosfs, newfs_msdos and fsck_msdos (2026-11-29)

An EFI system partition is FAT, and so are memory cards and USB sticks,
so Belka needs to read and write FAT to install itself and to update
its boot loader. This adds the file system, written from Microsoft's
published FAT specification (version 1.03) and its long-name
description, and the tools from NetBSD.

- **The file system** (`sys/fs/dosfs`, type `dosfs`, after UnixWare's
  name) reads and writes FAT12, FAT16 and FAT32 with long names. It is
  laid out like ext2fs, which it follows for locking, the vnode cache,
  and file data in the page cache:
  - the FAT type is from the cluster count alone, as the specification
    says; every FAT copy is written, unless a FAT32 volume says only one
    is in use; FAT32's FSInfo keeps the free count and the next-free
    hint, though the count is always recounted at mount;
  - a volume whose clean bit is clear is mounted read-only, as ext2 is;
    a read-write mount clears the bit until unmount or shutdown;
  - clusters may be smaller than a page, the same size, or larger
    (up to 64 KB). There are no holes: a write past the end first
    grows the file with zeroes;
  - names are UTF-8, and UTF-16 on disk; case is kept but ignored in
    lookups (ASCII only). A name that fits 8.3 in one case per part gets
    a short entry alone, with its case in the NT bits, as Windows does.
    Any other also gets a long name, with a short one made from it with
    a numeric tail. Names Windows would alter (a trailing dot or
    space) or cannot hold (`"*/:<>?\|`, control characters) are refused
    with EINVAL;
  - FAT has no inodes, owners or modes. A directory's node number is
    its first cluster. A file's is where its entry is, so it changes when
    the file is renamed, as on every FAT implementation. Everything is
    the superuser's, directories 0755, files 0644, or 0444 with the
    read-only attribute, which chmod sets. There are no links, special
    files, or other owners (EPERM). Times are UTC, kept to two seconds;
  - a file removed while open keeps its clusters until its last
    reference goes;
  - the root of FAT12 and FAT16 has a fixed number of entries, and
    ENOSPC once they are used. Other directories grow a cluster at a
    time, to FAT's limit of 65536 entries.
- **Disk nodes** (`/dev/vd0` and the rest) now read and write the disk,
  unbuffered, so the tools can work on them. A partial sector is read,
  changed and written back. `stat` gives the disk's size and, as
  `st_blksize`, its sector size, since Belka has no disk ioctls. Writing
  is refused (EBUSY) while the disk, the disk it is part of, or a part
  of it is mounted.
- **Tools:** NetBSD's `newfs_msdos` and `fsck_msdos`
  (`contrib/netbsd/sbin`), static in `/sbin`. `newfs_msdos` is built as
  `makefs` builds it, without disklabels. Both take a disk's size and
  sector size from `fstat`, and there are no snapshots (`-x`) or fstab.
  These changes are marked in the files.
- **Not yet:** `mount` still takes an untyped disk to be ext2, so FAT
  needs `-F dosfs`. (Superseded: see
  [dmesg, mount's probe and the power button](#dmesg-mounts-probe-and-the-power-button-2026-11-29).) Lookups fold only ASCII case. Nothing is
  preallocated, and a cluster larger than a page is zeroed on disk
  before its pages are written over it.

**Testing:** the self-test boot attaches empty FAT12, FAT16 and FAT32
volumes made by the host's `mkfs.fat`, with clusters of 1 KB, 512 bytes
and 8 KB. The self-tests cover:
- long and short names, case, UTF-8, the generated tails, 255-unit
  names and the names refused;
- data across clusters and pages, a write past the end, truncation
  down and up;
- directories over several clusters, renames across directories, over
  files and empty directories, and of a name's case only;
- a file removed while open;
- filling FAT16's fixed root;
- persistence across remounts, and a read-only mount.

Afterwards the host's `fsck.fat` must find each volume clean and list
the files left there by their long names. A copy of Limine's EFI image,
written by mtools, is read as well, by long and short names.
`test-boot` gives the normal system a blank disk. On it
`/usr/tests/fattest.sh` makes FAT16 and then FAT32 with `newfs_msdos`,
checks them with `fsck_msdos`, mounts and fills each, checks again,
and reads back read-only. The host's `fsck.fat` checks the result.

## USB mass storage, and a live USB stick (2026-11-29)

A machine with nothing but USB to boot from, or one whose disks must
not be touched, needs Belka on a stick: the boot loader and kernel on
its EFI system partition, the root on the stick too. The driver was
written from the USB Mass Storage Class Bulk-Only Transport
specification (1.0) and T10's description of the SCSI block commands.

- **Bulk endpoints** (`usb_bulk_open`, `usb_bulk_xfer`,
  `usb_bulk_clear` in `dev/usb/usbvar.h`). Each has a 64 KB buffer
  that is one aligned block below 4 GB, so a transfer is a single TRB
  (none crosses 64 KB) and ends in exactly one event, short or not. A
  SuperSpeed endpoint takes its burst from the companion descriptor.
  - A transfer with no answer stops the endpoint and starts its ring
    past the TRB (Stop Endpoint, Set TR Dequeue Pointer).
  - A stall is cleared on both sides: Reset Endpoint and Set TR
    Dequeue Pointer for the controller, CLEAR_FEATURE(ENDPOINT_HALT)
    for the device.
- **Waits now sleep.** Commands, control transfers and bulk transfers
  had waited by polling the semaphore once a tick, as a timed semaphore
  was missing. That cost a disk three ticks a command: 800 reads took 24
  seconds. A wait now sleeps on the semaphore with a callout to wake
  it at the deadline, and `untimeout` makes sure the callout is gone
  before the wait returns. The same reads take 14 ticks. A device
  unplugged wakes whoever waits on it at once.
- **The disk** (`dev/usb/umass.c`): an interface of class 8, subclass
  6 (SCSI), protocol 0x50 (bulk-only).
  - Each command is a wrapper, its data and a status. A stall in the
    data stage is cleared and the status read; a stall on the status
    is cleared and the status read once more.
  - Anything else wrong (a bad or mismatched status, a phase error, no
    answer) is the specification's reset recovery: a mass storage reset,
    then both endpoints cleared. A failed command is tried three times,
    its sense asked for each time.
  - At attach: INQUIRY, which must say a disk; TEST UNIT READY until
    ready, for up to ten seconds; READ CAPACITY (10), or (16) for a
    disk past 2 TB.
  - Reads and writes are READ/WRITE (10), or (16) past 2^32 sectors,
    64 KB at most. Flushing is SYNCHRONIZE CACHE, whose refusal by a
    stick with no cache is not an error.
  - Only LUN 0 is used. The disk is `ud` and a unit (`ud0`). Once
    unplugged its requests fail, but its name stays, as Belka cannot
    take a disk away.
- **Partitions of a disk plugged in later:** the boot's GPT scan runs
  once every driver has attached, so a disk registered after it has its
  partitions scanned when it comes (`blkdev_disk_added`).
- **The live stick** (`make live-image`, `tools/mklive.sh`): a GPT
  with a 64 MB FAT32 system partition and a root image of its own,
  whose `/etc/vfstab` names `ud0p2` (`mkroot.sh -r`). `ROOT_SIZE` sets
  that root's size. Limine boots the kernel with `root=ud0p2`, so the
  stick must be the only USB disk at boot.
  - The system partition is made by `tools/mkesp.c`, a host program that
    writes a FAT32 image holding the given files. Building a bootable
    disk then needs no FAT tools: mkfs.fat cannot add files, and
    mtools is not to be assumed. `limine.conf` needs a long name.
- **Not yet:** other LUNs, UAS (the USB Attached SCSI protocol),
  removable-medium changes (a card reader's), and more than one command
  in flight.

**Testing:** the self-test boot has a copy of the test disk on QEMU's
`usb-storage`, at SuperSpeed, on which the block-device self-tests run
as on the other disks. By hand, through the QEMU monitor, a stick with
a GUID partition table was plugged in after boot, its partitions
registered, and unplugged. The live image, the only disk attached,
booted through OVMF from USB to a login prompt, with `ud0p2` as root.

## The I219 (2026-11-29)

The I219 is the LAN of Intel's 100 and 200 series chipsets (Skylake
and Kaby Lake machines): the MAC in the chipset, of the e1000 family,
and the PHY a chip of its own. It is a case of `e1000g`, flagged
`E1K_PCH`, written from Intel's datasheets for the I219 and its
chipsets. What differs from the 82574 is at attach (`pch_reset`):

- **The PHY** is reached through MDIC, at MDIO address 1 or 2, whichever
  answers, only while the driver holds MDIO ownership (EXTCNF_CTRL's
  software flag). The chipset's management firmware shares it.
- **Waking the PHY.** It may not answer: the MAC's link to it may be
  on SMBus (a sleep left it so), or it may be in its lowest power
  state. The driver first clears CTRL_EXT's FORCE_SMBUS, then, if need
  be, cycles its power through the LANPHYPC pin.
- **The reset** is the MAC's, with the PHY's too if the firmware allows
  it (FWSM). Then the driver waits for LAN_INIT_DONE, wakes the PHY
  again, and restarts autonegotiation.
- **Before the reset,** rings the firmware left in use are flushed when
  the chipset asks (PCI configuration space, 0xe4): a dummy frame from
  a ring of the driver's own, then the receive ring briefly enabled. The
  100 series' clock gating settings (FEXTNVM7, 9 and 11) are set before
  and after.
- **CTRL_EXT's DRV_LOAD** tells the firmware a driver has the device.
  The multicast table has 32 entries, not 128. The interrupt is MSI.
- **The station address** is loaded from the chipset's flash at reset.
  If its valid bit is missing, an address that is neither all zeroes
  nor a group's is taken anyway.
- **The live stick's** `rc.conf` (`mkroot.sh -r`) takes an address for
  `e1000g0` by DHCP as well as for `vionet0`, so the same stick serves
  in QEMU and on such a machine.
- **Not yet:** turning off the PHY's lowest power state through the
  firmware (H2ME) or the PHY's own registers. Also missing are K1 (the
  MAC-PHY link's power state) at gigabit speed, Wake on LAN, and the
  chipsets after the 200 series, whose device numbers are not taken.

**Testing:** QEMU has no I219. The 82574 and 82540EM still pass
`ethertest`, and the live stick on an `e1000e` in QEMU leased an address
for `e1000g0` from QEMU's DHCP server. The I219 itself (8086:1570) is
to be tried on a Skylake machine from the live stick. Its attach says
what fails at each step: MDIO ownership, the PHY not answering before
or after reset, no LAN_INIT_DONE. It also prints the PHY's identifier
and address, and whether management firmware is present.

## dmesg, mount's probe and the power button (2026-11-29)

Three things for running on a real machine with no serial port, such
as a Skylake machine booted from the live stick.

- **The message buffer.** Everything the kernel prints (printf, not
  what processes write to the console) is also kept in a 64 KB ring in
  the kernel's data, `subr_prf.c`, under printf's own lock. It is
  there from the first message, before the console exists.
  `/dev/msgbuf` (devfs, 0444) reads the buffer as it is at each read,
  oldest first. Belka's `dmesg` (`/sbin`, static) copies it out, so
  `dmesg > /mnt/boot.log` on the stick's ESP brings a boot's messages
  home after they have scrolled off the screen.
- **mount's probe.** Since disk nodes read, `mount` with no type looks
  at the disk's first 2 KB: ext2's magic at byte 1080 means ext2fs.
  A FAT boot sector means dosfs: a jump, a sector size of 512 to 4096,
  sectors per cluster, and the 0x55 0xaa signature. Anything else is
  still taken to be ext2.
- **The power button** asks for an orderly power-off. Machines report
  it either as ACPI's fixed event or as a PNP0C0C device that notifies
  0x80, so both get uACPI handlers. They call `shutdown_request`, which
  only wakes a kernel thread, being safe in an interrupt. The thread
  does what `poweroff` does: init starts no more logins (SIGTSTP),
  every process is asked to end (SIGTERM) and given two seconds. Then
  `uadmin`'s A_SHUTDOWN runs, its work now a function of its own: the
  rest killed, the file systems written back and clean, the devices'
  shutdown hooks, ACPI S5. Only the first press counts. Belka's init,
  NetBSD's, has no signal for power-off, so the kernel does it.

**Testing:** `boottest` checks that `dmesg` has the boot loader's line,
printed before the console came up, and the root's mount. It also checks
that `dmesg` refuses an operand. `fattest.sh` mounts its FAT
volumes read-only with no type given. The power button, pressed from
QEMU's monitor at the login prompt, powered the machine off, and the
root image was clean for e2fsck.

## GPT, Home and End, and NVMe queues per processor (2026-11-29)

- **gpt** (`usr/sbin/gpt`, static in `/sbin`): Belka's own, for
  partitioning a disk to install on. NetBSD's `gpt(8)` is built around
  disklabels, wedges and disk ioctls Belka does not have.
  - `show`, `create [-f]`, `add -t type [-l label] [-b start]
    [-s size] [-i index]` and `remove -i index`, on a disk's node or an
    image file.
  - Types are efi, linux (ext2), swap, basic (FAT data) and bios.
  - A new partition starts on the first free megabyte, and takes the
    free run from there unless given a size.
  - The table is UEFI's: 128 entries, the protective MBR, and the
    primary and backup copies, both written every time. It is read from
    whichever copy checks, with a word when it is the backup.
  - Sectors are the disk's (`st_blksize`), or 512 for a file. GUIDs come
    from `/dev/urandom`.
  - The kernel registers partitions at boot or when a disk is plugged
    in, so a changed table is seen then. Writing a disk that is
    mounted, or part of one, is refused by the disk's node.
- **Home and End:** the console's TERM is now `belka`
  (`etc/terminfo.belka`, appended to NetBSD's descriptions on the root
  image). It is `vt100` with what the framebuffer does beyond one: the
  8 ANSI colors, and erasing, inserting and deleting characters and
  lines. It also has the keys the keyboards send: Home and End
  (`ESC O H`, `F` in keypad mode), Insert, Delete, Page Up and Down,
  Shift-Tab, and F5 to F12 as xterm sends them.
- **NVMe queues per processor:**
  - There is an I/O queue pair for each processor, as many as the
    controller grants (Number of Queues) and its MSI-X vectors allow,
    16 at most. Vector 0 is the admin queue's, polled.
  - Each pair has its own locks, command identifiers, requests and PRP
    lists, and its completions on a vector of its own.
  - That vector is placed on the pair's processor
    (`pci_msix_establish_on`, `intr_establish_msi_on`, new; `intr_cpu`
    says where a vector went), so a request is submitted and completed
    on the processor it started on.
  - A processor without a pair of its own shares one by turns.
  - A reset fails every pair's requests and makes them all again. It
    fails if the controller then grants fewer than at attach.

**Testing:**
- `gpt`, in `test-boot` (`fattest.sh`): a table made, refused over
  itself without `-f`, partitions added, shown, removed, and a
  partition too large refused. On the host, its tables pass `sfdisk
  --verify`, and with the primary header wiped it reads the backup.
- `utiltest` checks `belka`'s Home, End and colors, and that the
  console uses it.
- NVMe: the self-test boot's controllers come up with 4 queues on 4
  processors (and one with `SMP=1`). The block, concurrent-read,
  ext2 and lost-completion recovery self-tests pass.

## Waiting for the root disk (2026-11-29)

**Context:** The first live-stick boot on a real machine panicked with
"cannot mount the root file system from ud0p2: error 6". The xHCI
driver finds devices on its own thread, which runs after
`configure()`. Under QEMU the stick is registered before the root is
mounted, but on hardware it comes later: the ports have to power up
and reset, and the stick has to become ready.

**Decision:** If the disk named by `root=` is not registered yet,
`start_init` waits for it: up to 30 seconds, checking every tenth of
a second, after printing "init: waiting for the root disk". If the
disk never appears, it lists the disks it found before panicking, so
that a boot with no serial console still shows on screen what went
wrong.

**Testing:** The live image boots in QEMU to a login prompt with the
stick behind a hub. With `root=ud9p2` it waits, prints "the disks
are: ud0 ud0p1 ud0p2", and panics as before. `make test` and
`test-boot` pass.

## The I219 on hardware: errata and a report (2026-11-29)

**Context:** On a NUC6i5SY, the I219-V (8086:1570) attaches, its PHY
answers at address 2, and the link comes up at 1000 Mb/s full
duplex, but dhcpcd times out without an offer. The machine has no
serial line, and nothing showed which half of the device had failed.

**Decision:**
- `e1k_txinit` now does on the PCH what the ICH and PCH drivers do,
  and what "The I219" left out:
  - The second queue's TXDCTL bit 22, as for the first.
  - The TARC0 and TARC1 arbitration bits.
  - The 100 series errata: TARC0's multiple-request bits (28 and 29)
    and IOSFPC's RDMTS bit.
  - CTRL_EXT bit 22.
- For the first 90 seconds after the link first comes up, the driver
  prints a report every 15 seconds:
  - The device's counters: sent, good sent, received, good
    received, missed, receive errors, CRC errors.
  - The frames passed up to and down from the streams, and the
    interrupts taken.
  - The ring heads and tails, and STATUS, CTRL, RCTL and TCTL.

  The reports go to the console and to `dmesg`. They tell apart
  frames that never leave, frames that arrive but are missed or
  dropped, and interrupts that never come. The report's own flag is
  kept apart from the ICR causes, because ICR bit 31 is the device's
  "interrupt asserted" bit.

**Testing:** On QEMU's 82574 the reports print, and the counts match
the DHCP exchange (6 sent, 2 received). The errata are only for the
PCH, so QEMU does not exercise them. `make test` and `test-boot`
pass, and the GCC and Clang `WERROR=yes` builds are clean.

## The partition scan and a disk found during it (2026-11-29)

**Context:** One live-stick boot still waited for `ud0p2` until the
timeout, although `ud0` was there. `blkdev_scan_partitions` copied the
list of disks, scanned them, and only then set `gpt_scanned`. A USB
disk registered in that window was not in the copy, and
`blkdev_disk_added` still saw no scan finished, so its partitions were
never looked for.

**Decision:**
- `gpt_lock` makes the boot's scan and `blkdev_disk_added` take turns.
- Each disk records whether it has been scanned (`bd_scanned`).
- The boot's scan walks the registry to its end instead of working
  from a copy.

So a disk is scanned exactly once, by whichever comes second. The
registry's lock and `gpt_lock` are now set up by `blkdev_init`, which
`main` calls before `configure()`. The lazy set-up on first
registration stays as a fallback.

## The I219's K1 at 1000 Mb/s (2026-11-29)

**Context:** The report from "The I219 on hardware: errata and a
report" showed the failure on some boots: transmit fine (TDH keeping
up with TDT, every frame good), and nothing received at all (TPR 0,
nothing missed). Other boots worked.

**Decision:** At each change of the link, `pch_k1` does what the
Intel drivers do for these chips:
- At 1000 Mb/s, K1 is turned off in the Kumeran K1_CONFIG register,
  FEXTNVM6's REQ_PLL_CLK is set, and K1 is restored. This keeps the
  PLL's clock running, so the low-power state cannot stop the
  receive path.
- At other speeds, or with the link down, REQ_PLL_CLK is cleared.

## Belka 0.1-CURRENT (2026-11-29)

The first release name, after the live stick booted and leased an
address on a NUC6i5SY's I219-V on four boots in a row. The kernel's
banner says "Belka 0.1-CURRENT". `uname` gives release "0.1" and
version "CURRENT", the System V split of the two. The I219 report
("The I219 on hardware: errata and a report") is now printed only
with `e1000g_report` on the command line, for the next machine.
See [Belka 0.2-CURRENT](#belka-02-current-2026-12-08) for the current release.

## The log driver, syslog and syslogd (2026-11-29)

**Context:** mlibc's `syslog()` sent datagrams to `/dev/log` over an
AF_UNIX socket, which Belka's stream-only local sockets don't have, so
nothing that programs logged went anywhere. There was no syslogd.

**Decision:** Logging is System V's, through a STREAMS log driver.
- **The driver** (`kern/str_log.c`, `<sys/strlog.h>`) serves two
  clone devices, `/dev/log` (0666) and `/dev/conslog` (0222).
  - **A message** is a `log_ctl` in the control part and its text in
    the data part, or plain text, which gets the user's notice
    priority.
  - **Where it goes:** `SL_CONSOLE` sends it to the console logger,
    `SL_ERROR` to the error logger, and `SL_TRACE` to the trace logger
    whose `trace_ids` match. Anything written to `/dev/conslog` is a
    console message.
  - **Loggers** register with `I_STR` and `I_CONSLOG`, `I_ERRLOG` or
    `I_TRCLOG`. Only the superuser may, and only one stream per kind.
    Each message reaches its logger stamped with `lbolt`, the time,
    and its kind's sequence number.
  - The numbers and the `log_ctl` layout are System V's names, with
    fixed-width fields. `abi.def` checks them against mlibc's copy.
- **The kernel's messages:**
  - `strlog()` works from any context. It formats into a ring of 32
    entries under `log_lock`, which the loggers' service procedures
    empty.
  - What the kernel prints reaches the console logger as `kern.notice`
    lines. The logger polls the message buffer ten times a second
    (`qtimeout`, `msgbuf_read`). The first logger after boot starts at
    the buffer's beginning, so the boot is logged; a later one carries
    on where the last left off.
  - A console message with no console logger is printed on the
    console, so it is in the buffer for syslogd to read later.
- **One syncq for the module:** the stream head now gives every
  `SQLVL_MODULE` device entry with the same streamtab one syncq. That
  makes `/dev/log` and `/dev/conslog` writers and the loggers take
  turns.
- **mlibc** (its belka branch) has its own `sysdeps/belka/generic/
  syslog.cpp`: `openlog`, `syslog` and `vsyslog`, `setlogmask`, and
  `closelog`. It puts each message to `/dev/conslog` as "ident[pid]:
  text", with `LOG_CONS` and `LOG_PERROR`. mlibc's generic version is
  not built for Belka. That version never set `LOG_PID`, because it
  kept the options in a variable it never read.
- **syslogd** (`usr/sbin/syslogd`, Belka's own) registers with
  `I_CONSLOG` and reads messages with `getmsg`.
  - Each message is written as "Mon dd hh:mm:ss host text" to the
    actions of `/etc/syslog.conf`. Kernel messages get a "kernel: "
    prefix.
  - Selectors are facility.level, with `*` and `none`. Actions are
    files, users (through utmpx) or `*`. There is no remote logging:
    an `@host` line is reported and left out.
  - "Last message repeated N times" replaces repeats. SIGHUP rereads
    the configuration.
  - It starts from `rc.d/syslogd`, after the file systems are
    mounted and before `SERVERS`.
  - The base system's logs are `/var/adm/messages`, `authlog` and
    `cron`. The console gets errors but not the kernel's lines, which
    the kernel prints there itself.
- `logger` is NetBSD's. Its RFC 5424 `syslogp` is mapped to `syslog`
  in the compat header, which drops the message id and structured
  data.

**Testing:** In `test-boot` (utiltest):
- syslogd is running.
- `logger` notices reach `/var/adm/messages` and debug messages don't.
- The kernel's "vfs: root is" line is in `messages`.
- `auth.info` reaches `authlog`.
- `logger -s` also writes to standard error.
- A second console logger is refused.

`test-console` passes, and the console no longer shows the kernel's
lines twice.

## cron and the small utilities (2026-11-29)

**Decision:**
- **cron** is ISC cron 4.1, as NetBSD has it, without PAM or login
  classes. Its spool is `/var/cron/tabs` (mode 0700), with an empty
  `deny`. The system's table is `/etc/crontab`, with `/etc/cron.d`.
  `crontab` is set-user-ID root. It starts from `rc.d/cron`, after
  syslogd, and logs to `cron.info`.
- **No mail:** Belka has no mail. `/etc/crontab` sets `MAILTO=""`. A
  user table's output is lost unless the command sends it somewhere.
- **The utilities**, from NetBSD and dynamic, in `/usr/bin`: `cal`
  (over libterminfo), `nohup`, `split`, `csplit`, `fold`, `rev`,
  `yes`, `nl`, `join`, `expand`, `unexpand`, `pr`, `script`,
  `renice`, `kill` and `sync`. Each is built by `mk/userland.mk`'s
  `small_tool` rule.
- **Left out:**
  - `cksum`: its licence has an advertising clause.
  - `fmt`: it needs mail's header parser.
  - `time`: it needs csh's sources, and the shells have it built in.
  - `w` and `uptime`: they need a load average the kernel doesn't keep.
- **The compat library** gained what these use:
  - `signalname`, `signalnumber` and `signalnext`.
  - `raise_default_signal` (pax's own copy was removed).
  - `fgetwln` and `strvisx`.
  - BSD's `st_*timensec`, `SIZE_T_MAX`, `MAXBSIZE` and `bswap*`.
  - A `linux/limits.h`, because the host compiler defines `__linux__`.

  None of the imported files is changed.

**Testing:** In utiltest:
- cron is running.
- `crontab -` installs a table, and `crontab -l` and `crontab -r`
  work.
- Each utility gives its expected output.

`kill -s TERM` is checked by the job ending early, not by its status:
mksh's `wait` gives 0 instead of 143 for a job a signal ended. That
is a separate problem, recorded here.

## Swap and paging (2026-11-29)

**Context:** An anon owned its page for good, and nothing gave memory
back when it ran short. Mapped file pages were already reclaimed: a
mapping holds its page, and a page nobody holds goes on the cache
list, where the allocator recycles it.

**Decision:** Anonymous memory is paged, in the System V way, with
IRIX's reverse map and clock.
- **The reverse map** (amd64 HAT):
  - Each managed page keeps a list of its user translations
    (`p_pv`), one `(hat, va)` entry each, under one of 256 hashed
    spin locks taken after `h_lock`.
  - `hat_pagesync` tests and clears the accessed bits.
  - `hat_pageunload` removes every translation. From the page it takes
    each `h_lock` only with `spin_trylock`, and it holds each hat (a
    new reference count) while flushing, since its process may be
    ending.
  - `hat_softlock` keeps the pager off an address space.
- **Swap devices** (`vm/vm_swap.c`, `<sys/swap.h>`):
  - `swapctl(cmd, arg)` is System V's `uadmin(A_SWAPCTL, cmd, arg)`,
    with `SC_ADD`, `SC_REMOVE`, `SC_LIST`, `SC_GETNSWP` and
    `SC_GETUSAGE`, and System V's `swapres`, `swapent`, `swaptable`
    and `swapusage`. Starts and lengths are in 512-byte blocks.
  - A device is a disk or a partition, never a file. It can't be
    mounted or written through its node while it's in use.
  - A slot is a page on a device: the device's index in the top four
    bits, the page in the low 28. Each page has a bit in a bitmap and
    an owner (its anon).
  - `SC_REMOVE` marks the device `ST_INDEL` and brings every page on
    it back in (`anon_swapin`) before letting it go. It returns EBUSY
    if they won't all fit.
  - Up to 8 devices; pages are spread over them in turn.
- **Anons** gain a slot and a lock.
  - The lock is one of 64 hashed mutexes, taken after `am_lock`. It
    covers the anon's page and slot.
  - A resident page names its anon (`PM_ANON` and `p_private`) from
    when it is published, which is once it is first mapped.
  - A fault holds the anon's lock from finding the page (reading it
    back if it is out, which frees the slot) until the page is mapped.
  - The pager tries the lock (`mutex_trylock`) and trusts the anon
    only once it holds it.
  - A page that is in has no copy on swap, so clean pages are written
    again. There is no dirty tracking yet.
- **The pager** (`vm/vm_pageout.c`) is a thread with a one-handed
  clock over the managed pages. An anon's page whose translations
  haven't been used since the last pass is written out and freed.
  - It runs ten times a second while free memory is below
    `lotsfree`, and when a fault waits.
  - `lotsfree` is a sixty-fourth of memory, between 1 MB and 256 MB.
    `minfree` is a quarter of that.
- **Waiting instead of failing:** with swap configured, user page
  allocations (`page_alloc_user`) stop at `minfree`, which is kept
  for the kernel and the pager's own I/O.
  - A fault that can't get a page waits for a pass (`page_wait`) and
    tries again, up to 8 times, then fails with `FC_NOMEM`.
  - `kmem_alloc` falls back, for a large block with no contiguous
    pages free, to separate pages mapped together in KVA. A sleeping
    caller (other than the pager) waits for the pager for each page.
- **read and write** soft-lock the address space from faulting the
  buffer in until the transfer ends. The copy, made under the file
  system's locks, then never faults.
- **The `swap` command** (`usr/sbin/swap`) is System V's: `-a name
  [low [length]]`, `-d name [low]`, `-l` and `-s`. mlibc gains
  `uadmin()`, `swapctl()`, `<sys/uadmin.h>` and `<sys/swap.h>`.
  `rc.d/swap` adds `/etc/vfstab`'s swap lines before `mountall`.

**Not yet:**
- Swap files.
- Dirty tracking, so clean pages aren't written again.
- Paging out file pages that are mapped.
- Shared writable file mappings, which need write-back through the
  mapping.

**Testing:**
- **The self-test** (`subr_selftest_swap.c`, on a 16 MB scratch disk,
  vd8):
  - Pages go out and come back with their data.
  - Pages shared by `fork` go out from both address spaces and are
    read back from either, then copied on write.
  - A soft-locked address space keeps its pages.
  - Freed anons give their slots back.
  - Removing the device brings its pages in first, and with no swap
    nothing goes out.
- **`test-boot`** (512 MB of memory, a 512 MB swap disk, vd3):
  - `swap -a`, `-l` and `-s` work, and a second `-a` and a mount of
    the disk are refused.
  - `swaptest` fills 640 MB, checks every page twice, and forks a child
    that checks half and writes a quarter, while the parent checks its
    own.
  - `swap -d` then brings back what the pager took from the other
    processes, and nothing is left on swap.
- `make test` (GCC, and `SMP=1`), the Clang `WERROR` build and
  `test-console` pass.

## Graphics: a privileged GPU process over a small kernel (decided 2026-11-29)

**Direction (not built yet):** the GPU driver runs in user space, as one
privileged process. The kernel's part is only what keeps the rest of
the system safe from that process and its device. A crash is a
process's death, which the kernel cleans up after.

**The kernel's part:**
- **PCI, MMIO and interrupt primitives:**
  - Claiming a function, and mapping its BARs into the owner.
  - MSI and MSI-X vectors delivered to the owner as events on a
    descriptor (`poll`).
  - Interrupt storms masked and counted against the owner.
- **Physical memory and DMA protection, through the IOMMU** (Intel
  VT-d first; the NUC's firmware has a DMAR table). Without it, a
  device a user process drives can DMA anywhere, so it is the base of
  everything else.
  - Each claimed device has its own DMA domain, reaching only memory
    given to its owner.
  - An unowned device's domain blocks all DMA.
  - Interrupt remapping, so a device cannot raise others' vectors.
  - IOMMU faults are logged and charged to the owner; repeated ones
    revoke the device.
- **Protected GPU page tables where necessary:**
  - With the IOMMU, a GPU's own page tables hold addresses inside its
    domain, so a bad entry reaches only its owner's memory.
  - The kernel manages GPU page tables only where the IOMMU cannot
    separate what must be kept apart: a GPU with no IOMMU in front, or
    contexts within one GPU.
- **Resource ownership and lifetime:**
  - A device handle (a descriptor from claiming the function), not
    root and `/dev/mem`.
  - Claiming detaches any kernel driver; one owner at a time.
  - BARs are mapped through a device-memory segment that keeps its own
    list of mappings, so all of them can be taken away. The pager's
    reverse map covers only managed pages.
  - DMA memory is a pinned memory object, wired against the pager. It
    is shared with clients as a descriptor.
  - Memory is freed only once it is unmapped from the domain and the
    IOMMU's translation cache is flushed.
- **Forced revocation and containment,** the same path whether forced
  (a watchdog, the superuser) or because the owner died:
  1. Mask the interrupts.
  2. Turn bus mastering off.
  3. Switch the domain to blocking.
  4. Unmap the BARs from every process.
  5. Reset the function (function-level reset, or a secondary bus
     reset).
  6. Free the memory.
- **The console:** the framebuffer console leaves the boot framebuffer
  alone once a GPU process owns the device. Messages and panics keep
  the serial line and the message buffer; a revoked display is not
  assumed to come back.

**Order, each piece testable in QEMU (which emulates an Intel IOMMU):**
1. VT-d remapping for the kernel's own drivers, one domain each.
2. Device handles and revocable BAR mappings.
3. Pinned DMA memory objects through the IOMMU.
4. Interrupts delivered to user processes.
5. Revocation, reset and the watchdog.
6. A user-space driver for a simple device (virtio-net or the e1000),
   before any GPU.

## Audio: dmedia's ports and sndio's server (decided 2026-11-29)

**Direction (not built yet):** after IRIX's digital media library and
sndio, and away from ALSA's mistakes:
- ALSA's big kernel interface.
- Its hardware-parameter negotiation and plug-in layers.
- Its sprawling mixer controls.
- Blocking reads and writes per device.

**Shape:**
- **The kernel driver is small.** It exposes a device's DMA ring and
  its position, with a timestamp (the frame count and the time it was
  reached, as dmedia pairs them), to one owner. It does no mixing,
  resampling or format conversion.
- **A sound server** (in the way of sndiod) owns the devices. It mixes
  and converts, and serves many clients from one thread driven by
  `poll`. One input never blocks another: every descriptor is
  non-blocking, and the server is woken by readiness, not by sleeping
  in a read.
- **Clients use ports** (dmedia's idea): a ring buffer per stream with
  a fill point. `poll` wakes the client when the port can take or give
  that much. A client can ask how many frames are fillable or filled,
  and when a frame was or will be played or recorded, so it can
  synchronise audio with video or other streams.
- **A dropout** is reported to the client, with the frames lost and
  when, and the stream goes on. Recovery is never a client's chore.
- **Small, fixed formats:** the server's few, and devices' native
  ones, converted only in the server.

## /proc stays small, after IRIX (decided 2026-11-29)

**Direction:** `/proc` remains what
[/proc and ps](#proc-and-ps-2026-11-14) made it, IRIX's and System V
Release 4.0's:
- **Files:** `/proc/NNNNN` for each process, plus `/proc/pinfo` for
  `ps`.
- **Asked with `ioctl()`, and nothing else:** no text files to parse,
  no per-process directories, and no files of system-wide
  information. That information has calls of its own (`sysinfo`, and
  others as needed).

**Tracing comes as System V's `PIOC` ioctls on a process's file:**
- Stopping and running it.
- Waiting for it to stop.
- Sets of system calls (entry and exit), signals and faults to stop
  on.
- Reading and writing its registers.
- Reading and writing its address space through the file.

That is enough for a `truss`-like tool, and later a debugger and core
files.

**Clean room:** the user may study what IRIX's `par` does to inform
this. What enters Belka is a description of its behaviour, in our own
words: its options, what it reports and how it uses `/proc`. Never its
code, disassembly, or text from IRIX's documents.

## Process activity tracing (decided 2026-11-29)

**Direction (not built yet):** a `par`-like process activity reporter
needs an event stream that runs while its targets run. That is a
facility apart from the stop-and-inspect `/proc` interface of
[/proc stays small, after IRIX](#proc-stays-small-after-irix-decided-2026-11-29),
which serves `truss` and debuggers. The reporter is Belka's own,
written from a description of the behaviour wanted. It reads Belka's
own trace format, not IRIX's.

**The kernel's part:**
- **Per-CPU event rings,** stamped with one monotonic clock and
  written without locks by the CPU that owns each ring.
  - Each ring carries progress markers, so a quiet CPU does not hold
    back the merge of the others.
  - Each also carries loss records, counting events dropped when it
    was full. Loss is reported, never hidden or made up.
- **The events:**
  - System call entry and return, with the arguments and the data
    they point to. Results and errors are kept apart, and a restarted
    call is kept apart from an error.
  - Signals sent and delivered.
  - A thread made runnable, switched in, switched out (with the
    reason, when known) and idle.
  - Fork, exec and exit, with stable thread identities, so a reused
    process ID never confuses the reader.
  - Disk requests queued, started and done.
  - The session's configuration: the clock's rate, the CPUs, the
    classes captured, and the system call ABI.
- **Argument descriptors** in the system call table: for each
  argument, whether it points at data, which way that data flows, and
  how long it is (fixed, from another argument, or the call's result).
  - Input is copied at entry; output is copied at return, bounded by
    the result, and not on error. Both are within the session's limit.
  - Unreadable or null pointers are left as plain values.
- **Targets:**
  - A per-process trace flag, inherited across fork when asked for,
    covering all of a process's threads.
  - A whole-system mode that leaves out the collector itself.
  - Permission is checked when a target is set up (the superuser, or
    matching real and saved ids), and a privilege-raising exec drops
    an unprivileged tracer. One session's data never reaches another
    session.
- **A trace device:** a collector opens it, chooses classes, CPUs,
  targets and limits, and reads records with `read` and `poll`.
  Commands are started held, and released once tracing is set up,
  through a handshake with no race.

**The trace format** begins with a magic number, version, byte order
and feature flags. Every record carries its length, CPU, timestamp and
type. A reader validates lengths, CPU numbers and counts, and stops
cleanly on short or malformed input. Missing data, such as a pointer
that was not copied or a scheduler field Belka does not record, is
marked missing rather than guessed.

**In user space:**
- `par` is a collector and reporter. It saves a trace to a file, reads
  one from standard input, or reports live, through one decoder.
- It merges the CPUs' records by timestamp below the progress marks,
  keeping each CPU's order.
- It reports system calls and signals, a summary of system calls,
  scheduling (run, queue and sleep times per thread, and idle and
  saturation per CPU), and disk I/O.
- Its tests are fixtures written for Belka: interleaved calls across
  CPUs, the split threshold, orphan returns, data direction and
  errors, inheritance, queue accounting, merging with loss, and
  malformed input.

**Not imported:** a reader for IRIX's trace files, which would need
IRIX's internal record layouts.

## The IOMMU: VT-d DMA remapping (2026-11-29)

**Context:** The first step of
[Graphics: a privileged GPU process over a small kernel](#graphics-a-privileged-gpu-process-over-a-small-kernel-decided-2026-11-29),
and of anything else that lets a device near memory it should not
reach.

**Decision:**
- **The units** come from the ACPI DMAR table (`arch/amd64/amd64/vtd.c`).
  - Each DRHD's scope says which devices it remaps: endpoints and
    bridges, with their paths followed through the bridges' secondary
    bus numbers. A unit marked for every other device on the segment
    takes the rest.
  - A unit whose scope is only display devices is left off. The GPU
    scans the boot framebuffer out by DMA, and Belka has no driver
    for it.
  - Faults are polled ten times a second. A few are reported each
    second: the device, read or write, the page and the reason. They
    are counted in all.
- **Domains:** `pci_md_iommu_init` runs after the bus scan, before any
  driver attaches.
  - Every function under an enabled unit gets a domain of its own: a
    context entry naming a second-level page table that maps nothing.
  - A function an RMRR names also gets that region mapped, as firmware
    requires.
  - Translation then goes on, so a device's DMA reaches nothing it
    was not given, from before its driver touches it.
  - Tables use 4 levels (48 bits) where the unit has them, else 3 (39
    bits). They are flushed from the caches when the unit's page walks
    are not coherent. Write buffers are flushed where the unit needs it,
    and new entries are invalidated too under caching mode.
- **The DMA interface** (`<dev/pci/pcivar.h>`):
  - `pci_dma_load(pd, pa, len)` gives the device the pages of that
    range, and `pci_dma_unload` takes them back. Both work from any
    context and never sleep.
  - **A page is mapped at its own physical address,** so the address a
    driver gives its device is still the physical one, with an IOMMU or
    without. No addresses are allocated, and what the IOMMU adds is that
    nothing else is reachable.
  - Each leaf entry counts its loads in bits the hardware ignores (52
    to 61), so two buffers in one page are loaded and unloaded
    separately.
  - The last unload of a page invalidates its IOTLB entry (one page, or
    the domain for several) before returning.
  - Without an IOMMU, or for a device under none, loading does
    nothing.
- **Every driver loads what it gives:**
  - virtio: the rings at queue set-up, and each buffer page as it is
    queued, unloaded as the request completes.
  - AHCI: the port page and command tables, and each command's pages,
    unloaded after completion or recovery.
  - NVMe: the queues, PRP lists and identify page, and each I/O's
    pages, unloaded after completion or reset.
  - xHCI: every ring, context, scratchpad and transfer buffer, kept for
    good.
  - e1000g and rtl8139: their rings and buffers, kept for good.
  - A load that cannot get a table page fails: the command gives
    ENOMEM, or the attach fails.
- **`iommu=off`** on the command line (it can be typed in Limine's
  editor at boot) leaves every unit off.

**Not yet:**
- Interrupt remapping (since done:
  [Interrupt remapping, and a function's DMA blocked](#interrupt-remapping-and-a-functions-dma-blocked-2026-11-30)).
- Queued invalidation (since done, the same entry), and batching
  unloads.
- Fault interrupts, in place of polling.
- Requester-ID aliasing behind PCIe-to-PCI bridges.
- Units on segments other than 0.
- The device handles, pinned memory and revocation the GPU process
  needs.

**Testing:** The QEMU tests now run with QEMU's `intel-iommu`
(`QEMU_IOMMU=` turns it off).
- The self-tests pass with every device remapped (23 of them: virtio,
  NVMe, AHCI, xHCI, e1000e, e1000 and rtl8139), and without an IOMMU.
- A new self-test (`subr_selftest_iommu.c`) checks loading, unloading
  and two loads of one page. It has an NVMe controller write IDENTIFY
  data to a page it was not given: the page stays untouched and the
  fault is recorded. The same write, loaded, lands.
- `test-boot` passes under remapping, `swaptest` included, and so do
  `test-console`, `SMP=1` and Clang.
- The live image boots under it, over xHCI and e1000e.
- Not yet tried on the NUC.

## Two test findings: mksh's sleep, and orphaned groups (2026-11-29)

- **mksh's builtin `sleep`** in a background subshell catches SIGTERM.
  `select` returns EINTR, `c_sleep` returns 0, and the subshell exits
  with 0, so `wait` gives 0 where 143 is expected. The same mksh R59c,
  built for the host, does the same, and an external `/bin/sleep` gives
  143 on Belka. So it is mksh's behaviour, not Belka's.
  `usr/tests/waittest` now checks the path a shell uses: a child killed
  by SIGTERM, reaped from a SIGCHLD handler with `waitpid(-1, WNOHANG |
  WUNTRACED | WCONTINUED)`, is reported as killed by SIGTERM.
- **boottest's stopped child** was sometimes not shown stopped. boottest
  runs in the background in `rc`'s process group. When a daemon's
  parent leaves that group (syslogd and cron each daemonize), the group
  can become orphaned while the child is stopped. The kernel then
  rightly sends the child SIGHUP and SIGCONT, as POSIX requires. The
  child now has a process group of its own, tied to the session by
  boottest, so its group cannot be orphaned during the test.

## /proc control and truss (2026-11-29)

**Decision:** The stop-and-inspect half of
[/proc stays small, after IRIX](#proc-stays-small-after-irix-decided-2026-11-29),
with System V's ioctl numbers and names (`<sys/procfs.h>`).
- **Control:**
  - Opening a process's file for writing controls it. That needs the
    superuser, or the owner while the process runs as itself (real,
    effective and saved IDs the same).
  - `O_EXCL` makes an open the only control open. A process 0 thread
    cannot be controlled.
  - The tracing is its own reference-counted object (`<sys/prtrace.h>`),
    held by the process and by each control open. A waiter for a stop
    therefore outlives the process, and finds it gone (ENOENT) when exit
    detaches the object.
- **Stops:** a stop is the whole process's. The LWP that meets an event
  records why and what, wakes the waiters and parks. The other LWPs
  park the way a job-control stop parks them. SIGKILL is never traced,
  and ends any stop. The events are:
  - A requested stop (`PIOCSTOP`), taken at the next return to user
    mode. A sleeping call it interrupts is restarted afterwards
    (ERESTART), not failed.
  - Entry to and exit from the calls in two `sysset_t`s (`PIOCSENTRY`,
    `PIOCSEXIT`). A call to be restarted has not ended, so it stops at
    its exit later. `PRSABORT` fails a call at its entry with EINTR.
  - A traced signal about to be delivered (`PIOCSTRACE`). `PRCSIG`
    clears it, and `PIOCSSIG` replaces it.
- **The ioctls:**
  - `PIOCSTATUS`, `PIOCWSTOP` and `PIOCSTOP` answer a `prstatus`: the
    flags, why and what, the current signal, the pending, held and
    traced signals, the IDs, a call's number, arguments, results and
    error, and the stopped LWP's registers (`gregset_t`).
  - `PIOCRUN` with a `prrun`.
  - `PIOCKILL` and `PIOCUNKILL`.
  - `PIOCSFORK` and `PIOCRFORK`: children inherit the tracing.
  - `PIOCSRLC` and `PIOCRRLC`: the last control close clears the
    tracing and sets the process running.
  - `PIOCGREG` and `PIOCSREG`, checked as `setcontext` checks a
    context.
- **Memory:** read and write through the file at the address. Pages are
  faulted in, and written ones copied if private. The address space is
  soft-locked against the pager while they are copied. A page that
  can't be written (read-only text) ends the transfer.
- **Set-ID exec:** an exec that changes identity, under a tracer who is
  not the superuser, detaches the tracing.
- **`truss`** (`usr/bin/truss`, Belka's own) shows each call as
  `name(arguments) = result`, or `Err#n` and the error.
  - Path arguments are read from the process and shown as strings, and
    signals as "Received signal".
  - A command is held on a pipe until its tracing is set up, and shown
    from its first exec. It exits with the command's status.
  - `-p` takes a running process, which the last close lets go. `-f`
    follows children (fork, fork1, vfork, forkall), each traced by a
    truss process of its own.
  - Its table of call names is made from mlibc's numbers.

**Not yet:**
- A process asleep in a long call counts as stopped only when the call
  returns (System V counts it at once).
- Faults (`PIOCSFAULT`).
- Writing read-only text, for breakpoints.
- Core files, and a debugger.
- Following a fork that truss does not recognise leaves the child
  stopped.

**Testing:** `usr/tests/proctest`, in `test-boot`, drives a forked child
through every ioctl above:
- requested stops, with their status and registers
- its memory read and written
- entry and exit stops, with the call's result
- an aborted call
- a traced signal cleared
- a second exclusive open refused
- the last close letting it go

utiltest runs `truss` on a write, an error, a command's status, `-f`
across a shell's children, and `-p`.

## Two findings while testing truss (2026-11-29)

- mlibc's `fork()` is Belka's `fork1`. `truss -f` missed it at first,
  and the inherited tracing then left the child stopped with nobody to
  run it.
- mlibc's `getpid` never sets `errno`, so an aborted call is seen by its
  `-1`, not by `errno`.

## The trace stream and par (2026-11-29)

**Decision:** The design of
[Process activity tracing](#process-activity-tracing-decided-2026-11-29),
built.
- **The kernel** (`kern/kern_trace.c`, `<sys/trace.h>`) keeps a
  256 KB ring for each CPU.
  - A CPU writes its own ring, with interrupts off and the ring's lock
    held, and stamps each record with `gethrtime()` under that lock.
  - A record that does not fit is counted, and a `TR_LOST` record
    reports the count when there is room.
  - A read waits up to a tenth of a second for records. It takes every
    ring's whole records, then one `TR_PROGRESS` record for each CPU,
    stamped under its lock after the drain, so no earlier record of that
    CPU can still come. The first read begins with `TR_CONFIG`.
  - A read must have room for 64 KB (`TR_READMIN`), so that nothing
    drained is lost.
- **The events:**
  - System calls at entry and exit, from the dispatcher, with all six
    arguments. At exit come the results and error, and whether the call
    is to be restarted.
  - The data a call's pointers name, from a table of descriptors:
    - path strings in
    - write buffers in, up to their length argument
    - read buffers out, up to the result
    - `stat` structures out

    Each is cut to the session's limit, its whole size noted. Nothing is
    copied out on error, and unreadable pointers stay numbers.
  - Signals sent (`sigtoproc`) and delivered, with the handler.
  - Threads made runnable (`setrun`), and switched out (with the
    reason: sleep, preemption, yield or exit) and in (`swtch`), and
    idle.
  - Fork, exec, exit (with the wait status), and a target's name when
    it is added.
  - Disk transfers, started and done, in `blkdev_read` and
    `blkdev_write`.

  Threads are known by `kt_id`, which is never reused.
- **The device:** `/dev/trace` (mode 0666) serves one session at a
  time, ended by the last close or `TRIOC_STOP`.
  - `TRIOC_START` sets the classes (`TRC_PROC` always), the data limit
    (at most 1024) and `TRS_ALL` (the whole system but the reader, for
    the superuser only).
  - `TRIOC_TARGET` and `TRIOC_UNTARGET` add and drop a process: the
    superuser, or its owner while it runs as itself. With
    `TRT_INHERIT`, its children become targets as they are forked.
  - Ending a session clears every target, then calls every CPU, so
    that none can still be writing, before freeing the rings.
- **The trace format:** a saved trace is a `tr_filehdr` (magic
  `BELKATRC`, version, byte-order mark, header length, classes, clock
  rate, CPUs, ABI name), then the records as they were read. Every
  record is a `tr_rec` (type, length, CPU, time) and its payload.
- **`par`** (`usr/bin/par`, Belka's own) collects, saves (`-O`),
  reports live, or reports a saved trace read from standard input,
  through one decoder.
  - A command is held on a pipe until it is a target. A command alone
    means `-s -SS`. Collecting with no report needs `-O`. With no
    command and no `-p`, it traces the whole system.
  - It merges each CPU's records by time, below the lowest progress
    mark. Equal times go in CPU order, then in the order read.
  - System calls:
    - a call that takes 2,000 µs or less (0 with `-d`) is one line
    - a longer one is its entry, then `END-name() = result` at its
      return
    - a return with no entry is an orphan `END-`, counted in nothing
    - another entry first ends the pending one as entry only
  - Data: text quoted with control bytes escaped, binary in `<hex>`,
    cut by `-a` (30) and `-b` (16).
  - Errors show as `errno = n (description)`.
  - `-S` sums the calls by name (count, total, average), sorted by total
    time or with `-z` by name. `-n` and `-e` choose which calls are
    shown in the detail; the summary counts them all.
  - `-Q` reports each CPU's run and idle time, busy share and dispatches,
    and each thread's slices, migrations, run, queue and sleep times, and
    switch reasons. `-QQ` adds each event.
  - `-P` reports only some processes, and `-i` follows children.
  - Lost events are shown where they happened and noted at the end.
  - A malformed or cut trace stops the report, saying so, with status 1.
  - The table of call names is truss's, made from mlibc's numbers.

**Not yet:**
- A trace of the global and local run-queue state, or the lock that
  made a thread wait: Belka's scheduler does not report those.
- Argument descriptors for more calls.
- Network flow events.
- `-t` without a target, and anything else, ends at the next read
  after the time.

**Testing:**
- `usr/tests/parfix` makes small traces and `usr/tests/partest.sh`
  checks par's reports of them:
  - a return read first from another CPU meeting its entry
  - the 2,000 µs threshold, `-d`, and an orphan return
  - read and write data, binary display, `-a`, and an error with no data
  - `-e`, `-P`, `-c` and `-z`
  - scheduling: 4 ms asleep, 2 ms queued, 6 ms run in 2 slices, a CPU
    50% busy
  - loss
  - a malformed trace and a cut one

  The same checks run on the host build.
- utiltest runs par live:
  - a command's write with its data
  - a capture saved and replayed
  - the whole system's scheduling for a second
  - `-i` across a shell's child
  - `-p` on a running process
  - the whole system refused an ordinary user

  `make test` (also `SMP=1`), the Clang `WERROR` build and
  `test-console` pass.

## PCI device handles: a function driven from user mode (2026-11-30)

**Context:** steps 2 to 5 of
[Graphics: a privileged GPU process over a small kernel](#graphics-a-privileged-gpu-process-over-a-small-kernel-decided-2026-11-29),
on top of [the IOMMU](#the-iommu-vt-d-dma-remapping-2026-11-29): a
process given a PCI function, the memory and interrupt it needs, and
all of it taken back when the process is done or is made to be.

**Decision:**
- **The handle is a devfs node,** `/dev/pci/B:DD.F` (`<sys/pciio.h>`,
  `dev/pci/pci_user.c`), one per function, mode 0600, major
  `DEV_PCI_MAJOR`.
  - Any open may look: `PCIIOC_INFO` (identity, BARs, whether it is
    claimed, remapped, has MSI, how many MSI-X vectors, and the kernel
    driver that has it) and `PCIIOC_CFGREAD`.
  - **An open for writing is the claim:** the superuser's, of a
    function no kernel driver has, one at a time (a second gets
    `EBUSY`). The claim is the file, not the process, so it can be
    passed on like any descriptor and ends with the file's last close.
    Taking a function from a kernel driver is not done yet.
- **`PCIIOC_ENABLE`** turns on memory decoding and bus mastering, only
  where the IOMMU remaps the function; elsewhere it is refused (`EPERM`),
  since its DMA could reach anything.
- **BARs are mapped by `mmap`** at `PCI_MAP_BAR(n)`, shared mappings
  only: uncached, or write-combining where the BAR is prefetchable.
  I/O-space BARs are not mappable.
- **Device segments** (`vm/vm_segdev.c`, `<vm/seg_dev.h>`) carry these
  mappings. A new vnode operation, `vop_map`, lets a device file say
  what an offset maps (a physical address, its attributes, and the
  `devmap` it belongs to); `mmap` makes a device segment of it. The
  `devmap` keeps the list of every segment mapping it, in every
  process, through fork, splits and partial unmaps, so
  `devmap_revoke` can unload them all. A segment of a revoked map
  answers faults with `SIGSEGV`, and none can be made. Pages are
  loaded at fault time; they are not managed pages, so the pager and
  the reverse map never see them.
- **DMA memory** (`PCIIOC_DMAALLOC`): physically contiguous pages,
  zeroed, up to 4 MB, below a limit the caller gives for a device that
  cannot address everything (`page_alloc_below`). Each is loaded into
  the function's domain, mapped by the claimant at `PCI_MAP_DMA(id)`
  through a `devmap` of its own, and given back by `PCIIOC_DMAFREE`:
  unmapped from every process, unloaded from the domain (the IOTLB
  flushed), then freed. They are never paged.
  - The device's address is the physical one, as for the kernel's own
    drivers.
- **The interrupt** (`PCIIOC_IRQ`) is the function's first MSI vector.
  The handler only counts; `read` returns the count since the last
  read (a `uint64_t`), waiting for one. The device's own register
  acknowledges it, from user mode.
- **The claim ends** at the last close of its file, or by the
  superuser's `PCIIOC_REVOKE` through any open of the node, by one
  path:
  1. Bus mastering, memory and I/O decoding off.
  2. The interrupt let go.
  3. The BAR mappings unloaded from every process.
  4. A function-level reset where the function has one, its BARs and
     interrupt line restored and its command register left off.
  5. Each DMA allocation unmapped, unloaded from the domain, and freed.

  A revoked claim's file answers `EIO` (a waiting `read` wakes with it)
  and holds the function until it is closed, so a new claim cannot
  start under a process that still believes it has the device.

**Not yet:**
- A domain switched to blocking as its own step; until interrupt
  remapping, nothing keeps a device's MSI write from naming another
  vector. Both done since:
  [Interrupt remapping, and a function's DMA blocked](#interrupt-remapping-and-a-functions-dma-blocked-2026-11-30).
- MSI-X, more than one vector, `poll` on the interrupt, and storm
  masking. (Done since:
  [A claim's interrupts, faults and configuration writes](#a-claims-interrupts-faults-and-configuration-writes-2026-11-30),
  with charging IOMMU faults and `CFGWRITE`.)
- Taking a function from a kernel driver, and handing it back.
- Charging IOMMU faults to the claim, and revoking on repeated ones.
- A watchdog, secondary bus resets, and resets for functions without
  FLR.
- DMA memory shared with clients as a descriptor.
- `CFGWRITE`: the claimant cannot write configuration space at all.

**Testing:** `make test-boot` now has QEMU's `edu` device, and
`usr/tests/pcitest` (in utiltest) drives it from user mode:
- It finds the device under `/dev/pci`, claims it, and is refused a
  second claim and a private mapping.
- Its BAR mapped, it reads the identity register, inverts through the
  liveness register, and has the device compute 5!.
- Two DMA allocations below its 28-bit reach. The device's DMA engine
  copies one page into its own memory and back out into the other.
  Freeing one twice is refused.
- Its MSI is raised and read.
- Closed, the BAR and DMA mappings kill a forked child that touches
  them, and the function can be claimed again.
- Revoked through a read-only open: a waiting `read` and the claim's
  calls get `EIO`, its mapping faults, and the function stays held
  until the claim's file is closed.
- An ordinary user cannot claim it.
- Without the IOMMU (`QEMU_IOMMU=`) only the refusal to enable it is
  checked.

## Interrupt remapping, and a function's DMA blocked (2026-11-30)

**Context:** two items left open by
[PCI device handles](#pci-device-handles-a-function-driven-from-user-mode-2026-11-30).
A function a user process drives could send an MSI write naming any
vector on any CPU, and DMA remapping alone does not stop it: a write to
the interrupt range is an interrupt, not memory. A revoked function's
domain also still mapped its memory until each allocation was freed.

**Decision:**
- **Queued invalidation first** (`arch/amd64/amd64/vtd.c`): a unit that
  has it gets a one-page queue at start-up, and every invalidation from
  then on (context, IOTLB, interrupt entries) is a descriptor followed
  by a wait descriptor whose status write the caller spins for, under
  the unit's lock. Interrupt entries can only be invalidated this way.
- **One remapping table for every unit,** 512 entries:
  - **Entry v is message-signalled vector v.** Vectors are never
    reused and each belongs to one source, so the vector is the index
    and no allocator is needed. `pci_msi_establish` and
    `pci_msix_establish` pass their message through
    `pci_md_msi_remap`, which fills the entry (the vector, its CPU,
    fixed delivery) with the function's requester ID to be checked, and
    rewrites the message to name the entry. `intr_disestablish` clears
    the entry when a message source's last handler goes.
  - **Entry 256 + n is the I/O APIC pin of GSI n,** with the I/O APIC's
    requester ID from the DMAR scope. The I/O APIC driver keeps each
    pin's route, so the pins routed before remapping came on (the
    serial line, the RTC, the keyboard) are rewritten when it does.
  - Destinations are 32-bit under x2APIC (the unit's EIM), else xAPIC.
    A unit without queued invalidation, without interrupt remapping, or
    without x2APIC destinations while the CPUs use x2APIC, is left
    without it.
- **Old-format interrupts are let through** (`CFI`) only while the
  pins are rewritten, then blocked. QEMU's unit does not implement that
  bit and passes them regardless; the boot says so when the bit does not
  latch.
- **Interrupt faults** come in the same fault records as DMA faults and
  are reported as refused interrupts: the source, the entry and why.
- **`pci_dma_block`** marks a function's context entry not present
  (and back): every DMA it tries faults, whatever its domain maps. A
  claim's teardown blocks it just after turning bus mastering off, and
  the next claim's `PCIIOC_ENABLE` lets it through again.

**Not yet:**
- Posted interrupts, and moving an interrupt to another CPU.
- Requester-ID aliasing behind PCIe-to-PCI bridges (as for DMA).
- MSI with more than one vector (MME); HPET's message interrupts.

**Testing:** the QEMU machines now run `intel-iommu,intremap=on`, with
the split irqchip KVM needs for it, and the self-test machine has an
`edu` device. A new self-test drives it:
- Its DMA blocked while the page is still loaded: the write is stopped
  and faults ("no context entry"); let through, it lands.
- Its MSI delivered through its entry.
- Its MSI capability rewritten to name another source's entry: refused
  ("not its entry"), its handler not run.
- Its message in the old format, at its own vector: checked only where
  the unit shows it blocks them (not QEMU's).

`make -j1 test-all` passes, as do `test-boot` without an IOMMU, `SMP=1`
and the Clang `WERROR` build.

## A claim's interrupts, faults and configuration writes (2026-11-30)

**Context:** more of what
[PCI device handles](#pci-device-handles-a-function-driven-from-user-mode-2026-11-30)
left open: one MSI with a blocking read was enough for the edu device,
not for a GPU, and nothing stopped a device that kept faulting or let
its driver set it up through configuration space.

**Decision:**
- **Bus mastering needs both remappings.** `PCIIOC_ENABLE` now needs
  the function's interrupts remapped as well as its DMA
  (`PCI_INFO_INTREMAP`). A write to the interrupt range is an
  interrupt, which DMA remapping does not stop, so without interrupt
  remapping the device could raise any vector.
- **Interrupts** (`PCIIOC_IRQ`, `struct pci_ioirq`): up to `pq_want`
  vectors (at most 32), MSI-X where the function has it, else its one
  MSI. The call says how many it gave and which kind.
  - `read` returns a `uint64_t` count for each vector since the last
    read, as many vectors as the buffer holds, waiting until any has
    one.
  - `poll` reports `POLLIN` while counts are unread, and `POLLHUP` once
    the claim is revoked. The node is per function, so poll answers
    for the function, whichever open asks.
  - **Storms:** a vector with `PCI_IRQ_STORM` (1024) unread is masked
    (its MSI-X entry, or MSI turned off, with INTx off too) until the
    claimant next reads, and `pi_storms` counts it. A device cannot
    keep a CPU busy for a claimant that is not listening.
- **IOMMU faults are charged to the claim:** the fault poller passes
  each fault's requester ID on, and a claimed function with
  `PCI_FAULT_LIMIT` (8) of them is revoked. The poller runs in the
  clock interrupt, so a `pciwatch` thread does the revocation, by the
  same teardown as a close. `pi_faults` counts them.
- **Configuration writes** (`PCIIOC_CFGWRITE`): the claimant may write
  anything but what the kernel keeps. That is the header (the BARs,
  command, bus numbers), the MSI, MSI-X and PCI Express capabilities
  (messages, resets, the link), and the extended capabilities that
  would let a function reach past the IOMMU or make more functions
  (ATS, PRI, PASID, SR-IOV, ACS).

**Not yet:**
- Taking a function from a kernel driver, and handing it back.
- A watchdog for a claimant that stops answering, secondary bus resets,
  and resets for functions without FLR.
- DMA memory shared with clients as a descriptor.
- Reading interrupts is not limited to the claim's own file (the
  device's read has no file flags); only the superuser can open it.

**Testing:** `test-boot` now also has a virtio-rng function, which has
MSI-X and no Belka driver. `pcitest` adds these checks:
- A read with no interrupt set up is refused.
- On edu, four vectors asked for and one MSI given; poll empty, then
  `POLLIN` after a raise; a two-slot read returns one count.
- A storm of raises is masked at `PCI_IRQ_STORM`, the count read, and
  the next raise delivered.
- Configuration writes: the command register and the MSI capability
  are refused, a free dword is accepted, and a misaligned write is
  refused.
- A revoked claim polls `POLLHUP`.
- DMA aimed at memory the claim gave back: 8 faults, then the claim is
  revoked (`EIO`, `pi_faults`).
- On virtio-rng, two MSI-X vectors given, and the 32 cap applied.

## Time sharing: exact redistribution, and a yield ends no turn (2026-11-30)

**Context:** amends
[Scheduling classes](#scheduling-classes-2026-11-08). On one processor
`sproctest` hung now and then in its blocking tests. A share-group
child yielded in a loop, waiting to be killed; the parent, which was to
kill it, never ran again. A gdb dump of the stuck kernel showed why.
- **Rounding left the job in debt.** The two processes share a job,
  and it was the only active one. Redistribution handed the debit back
  through a fixed-point rate rounded twice, so a job of the default
  weight (6105) got back 10000 µs of the 10001 µs it was charged.
  Its balance ended every tick at −1.
- **The waiting parent was lowered for that debt** to `PRI_TS_OVER`,
  and never raised.
- **The yielding child was never lowered.** Redistribution does not
  lower a running thread, and the child never reached the end of a
  slice, because every yield gave it a fresh one.
- **Yield gives way only to equal or higher priority,** so the child
  spun forever.

**Decision:**
- **Redistribution rounds the total, not each share:** each job gets
  the rounded share of all the weight up to and including its own, less
  what went before. The shares add up to the debit exactly, so the
  balances sum to zero (less what the credit cap takes off) and a job
  alone is never in debt.
- **A turn ends only when the thread leaves the processor.** `swtch()`
  now gives a fresh slice, and the turn-end time the run queue sorts
  by, only to a thread that actually leaves, not to one that yielded
  with nothing to yield to. A thread that yields in a loop uses up its
  slice like any other, and its class can lower it.

**Testing:** a self-test (`test_ts_yielder`) sets up the hang in one
job of the default weight. A time-share thread yields alone for 20
ticks, then a spinner of its job wakes. Before the fix the spinner ran
0 ticks of the next 100; now it runs 90. The fair-share tests are
unchanged.

## A claim's resets, watchdog, and shared DMA buffers (2026-11-30)

**Context:** three items left open by
[A claim's interrupts, faults and configuration writes](#a-claims-interrupts-faults-and-configuration-writes-2026-11-30)
(the resets and the watchdog), and by
[PCI device handles](#pci-device-handles-a-function-driven-from-user-mode-2026-11-30)
(DMA memory shared as a descriptor).

**Decision:**
- **Resets** (`pciu_reset`): a claim's end resets its function by the
  best way it has.
  - A function-level reset, as before.
  - Else a trip to D3hot and back, where the function's power
    management says that resets it (`No_Soft_Reset` clear).
  - Else a reset of its secondary bus: only where its parent is a bridge
    and nothing else on that bus has a kernel driver or another live
    claim, since everything there is reset.
  - The BARs and the interrupt line are put back and the command
    register left off.
  - `pi_reset` reports the way a function has; `pi_lastreset` the one
    used when its last claim ended.
- **The claimant's watchdog:** `PCIIOC_WATCHDOG` sets a period in
  milliseconds (0 turns it off), and `PCIIOC_PET` within each period
  keeps the claim. A callout ten times a second finds a claim left
  longer, and the `pciwatch` thread revokes it, as it does one charged
  too many IOMMU faults. A GPU process that hangs loses its device even
  though it never exits.
- **Shared DMA buffers:** `PCIIOC_DMAEXPORT` gives one DMA allocation
  a descriptor of its own (`struct pci_ioexport`).
  - It is passed on like any descriptor (fork, a local socket).
    Whoever holds it maps the allocation, `MAP_SHARED`, from offset 0;
    reading or writing it is `ENXIO`.
  - It holds the allocation's device map, not the allocation. When the
    claim ends, the map is revoked before the pages are freed, so every
    mapping made through any descriptor goes, and a new `mmap` gets
    `EIO`.
  - This is how a GPU process will share buffers with its clients.

**Not yet:**
- Taking a function from a kernel driver, and handing it back.
- A reset for a function that has none of these: one that shares its
  bus, or a multi-function device whose other functions are busy.
- A D3hot reset has not run here: none of QEMU's devices take that path.

**Testing:** `test-boot`'s edu now sits alone behind a PCIe root port,
and the virtio-rng function behind another. `pcitest` checks:
- edu reports, and was given, a secondary bus reset; virtio-rng, a PCI
  Express endpoint, a function-level reset.
- A watchdog of 300 ms petted every 100 ms keeps the claim; left alone
  for a second, the claim is revoked.
- An exported allocation is mapped by a forked child, which sees the
  claimant's data and replies through it. Reading it, an unknown
  allocation, and a mapping past its end are refused. When the claim
  ends, the child's mapping faults and a new `mmap` gets `EIO`.

## A user-mode driver for a real device, before any GPU (2026-11-30)

**Context:** step 6 of
[Graphics: a privileged GPU process over a small kernel](#graphics-a-privileged-gpu-process-over-a-small-kernel-decided-2026-11-29):
drive a simple device end to end from user mode through its PCI handle,
the way the GPU process will, before any GPU.

**Decision:**
- **`pciuser=`** on the command line: a comma-separated list of
  `B:DD.F`, as `/dev/pci` names them. No kernel driver attaches to
  those functions, so they can be claimed. It stands in for taking a
  function from its kernel driver, which needs the drivers to be able
  to detach.
- **`PCI_MAP_UC`,** or'd into a BAR's `mmap` offset, maps it uncached
  even if it is prefetchable. A driver's registers must not be
  write-combined, and virtio's modern structures sit in a prefetchable
  BAR.
- **`usr/tests/uvnettest`** is a user-mode virtio-net driver (virtio
  1.0, the modern PCI interface).
  - It claims the function left to it, enables it, and finds the
    common, notify and device structures through its vendor
    capabilities, mapping their BAR uncached.
  - It resets the device and agrees on virtio 1.0, access through the
    platform's IOMMU, and the MAC address.
  - It sets up a receive and a transmit queue, each in a page of DMA
    memory, with the receive buffers in more, and takes two MSI-X
    vectors, the receive queue's on the second.
  - It sends an ARP request for QEMU's user-mode gateway, waits by
    `poll()` and `read()` on the handle for the receive interrupt, and
    finds the reply in the used ring.
  - In QEMU the device has `iommu_platform=on`, so its DMA really goes
    through the IOMMU: it reaches only what the claim allocated.

**Not yet:** a driver that serves the system (a network interface
fed from user mode), and taking a function from its kernel driver
instead of the boot option.

**Testing:** `test-boot` boots with `pciuser=3:00.0` and a third root
port carrying the virtio-net function, on a user-mode network of its
own. `uvnettest` (in utiltest) gets the gateway's ARP reply.

## User Ethernet interfaces, and a user-mode driver serving the system (2026-11-30)

**Context:** follows
[A user-mode driver for a real device, before any GPU](#a-user-mode-driver-for-a-real-device-before-any-gpu-2026-11-30),
which drove a device from user mode but served nobody. Here a user-mode
driver serves the system: the kernel's network stack uses a device that
only a user process drives, as the system's display will use a GPU that
only the GPU process drives.

**Decision:**
- **User Ethernet interfaces** (`net/uether.c`, `<sys/uether.h>`): an
  Ethernet interface whose driver is a user process.
  - Four units are made at boot (STREAMS devices are registered only
    then). Each is an Ethernet DLPI provider like any driver's,
    `/dev/ue<N>`, which netcfg attaches as `ue<N>`.
  - Its driver's side is `/dev/uether<N>`, opened by the superuser, one
    process at a time. `UETHER_SETADDR` gives the interface its station
    address. Each `write` is one frame the interface received, handed
    to the stack. Each `read` is one frame the stack sends, waiting for
    one. `poll` reports frames to send.
  - The stack's transmit routine may not wait. It copies each frame
    into a ring of 64 under a spin lock, and drops it when the ring is
    full or no process holds the unit.
- **`uvnetd`** (`usr/sbin/uvnetd`, uvnetd(8)) is a virtio-net driver in
  user mode that serves `ue<N>`.
  - It sets up the function as `uvnettest` does, gives the interface
    the device's address, and moves frames both ways. It waits on the
    PCI handle (receive interrupts) and on `/dev/uether<N>` (frames to
    send) with one `poll`.
  - It pets the claim's watchdog each turn, so the kernel takes the
    device back if the daemon wedges. A revoked claim (`POLLHUP`) ends
    it. SIGTERM resets the device and ends it.
  - It detaches once the device is up, unless given `-f`, and writes a
    pidfile with `-P`.

**Not yet:** a control queue (multicast, promiscuous mode), more than
one queue pair, checksum and segmentation offload, link state, and
interfaces made after boot.

**Testing:** `test-boot`'s user-driven virtio-net function now sits on
a user-mode network of its own, 10.0.3.0/24. utiltest starts uvnetd
for `ue0`, attaches it and gives it 10.0.3.15/24 with netcfg, and pings
the gateway (10.0.3.2) with the system's ping. The packets go through
the kernel's IP, `/dev/uether0`, uvnetd and the device's DMA behind
the IOMMU. Stopped with SIGTERM, uvnetd removes its pidfile. Without
the IOMMU, uvnetd may not have the function, and the check expects
that.

## STREAMS devices after boot, and user Ethernet interfaces on demand (2026-11-30)

**Context:** the STREAMS device table was filled at boot, and devfs
made its nodes at its mount, so a device could not appear or go later.
User Ethernet interfaces
([User Ethernet interfaces, and a user-mode driver serving the system](#user-ethernet-interfaces-and-a-user-mode-driver-serving-the-system-2026-11-30))
were therefore all made at boot, and no driver could be detached.

**Decision:**
- **`strdev_register` works at any time** (`kern/str_conf.c`).
  - The table only grows, and an entry is written before `nstrdev`
    counts it, so lookups take no lock. `strdev_reglock` (a spin lock)
    makes registrations take turns.
  - A device registered after devfs's mount gets its node from
    `devfs_strdev_added`, made before devfs counts it.
- **`strdev_unregister`** marks an entry gone. Lookup, readdir and open
  skip it, its name is dropped from the name cache, and its open
  streams are its driver's to finish with. A device of the same name
  registered later takes the entry over, and devfs brings its node up
  to date.
- **`dlether_unregister`** takes an Ethernet driver's device away: it
  is `EBUSY` while any stream has it open (a plumbed IP among them), and
  a stream racing it to open gets `ENXIO`.
- **User Ethernet interfaces come with their owner.** `/dev/ue<N>` is
  registered when `/dev/uether<N>` is first opened, and taken away at
  its close unless a stream still has it. If one does, it stays,
  dropping frames, for the next owner.

**Testing:** utiltest opens `/dev/uether1` from the shell: `/dev/ue1`
is there while it is open, and not before or after. The uvnetd ping
test still passes (`ue0` is plumbed, so it stays).

## A user interface's promiscuous mode, to its device (2026-11-30)

**Context:** a stream on a user Ethernet interface could turn on
promiscuous mode (as a packet capture does), but nothing told the user
driver, so its device never took the frames.

**Decision:**
- **The kernel side** (`net/uether.c`): the interface's `de_promisc`
  hook records whether the stack wants every frame and marks the state
  changed. The owner's `poll` reports `POLLPRI`, and `UETHER_GETSTATE`
  returns the state (`UETHER_PROMISC`) and clears the mark. A new owner
  is told the state as it stands.
- **uvnetd** negotiates virtio-net's control queue (`CTRL_VQ`,
  `CTRL_RX`) where the device offers it, as a third queue. On
  `POLLPRI` it sends `VIRTIO_NET_CTRL_RX_PROMISC` on or off and waits
  up to a second for the device's answer; `-v` reports each change.

**Not yet:** multicast filters (`DL_ENABMULTI_REQ` is not in dlether
either).

**Testing:** utiltest's `dlpromisc` holds `/dev/ue0` in physical
promiscuous mode for a second while uvnetd runs with `-v`. uvnetd
reports the device's promiscuous mode on, then off once the stream
closes.

## A function taken from its kernel driver for a claim, and given back (2026-11-30)

**Context:** until now a function could be claimed only if no kernel
driver had it, which `pciuser=` arranged at boot. A GPU will often have
a kernel driver, or a console on it, before its process starts, so the
kernel must let a driver go and take it back.

**Decision:**
- **Detaching:** a PCI driver may now have `pdr_detach`: 0 with
  everything it had of the function given back, or `EBUSY` while the
  function is in use. A claim (the superuser's open for writing) of a
  function that has a driver calls `pci_detach`, under the claim's
  lock. The claim proceeds if that succeeds; it fails with the
  driver's error, `EBUSY`, if the driver has no detach or cannot let go
  now.
- **Giving back:** when the claim ends, after its teardown (reset, and
  the IOMMU domain blocked), the domain is let through again and the
  driver attaches afresh (`pci_reattach`).
- **virtio-net is the first driver that can detach** (`vionet_detach`):
  1. Its interface is unregistered, `EBUSY` while a stream has it (a
     plumbed IP among them).
  2. The device is reset, which ends its DMA.
  3. Both queues' interrupts are let go.
  4. The receive thread is stopped; it frees what it holds and exits.
  5. The queues are taken apart (`vq_teardown`): every request still
     queued is unloaded from the IOMMU and freed, then the rings.
  6. virtio's PCI layer unmaps the device's registers, and the unit
     number is free again, so the driver comes back as the same
     `vionet<N>`.
- **Other drivers** (virtio's disk, NVMe, AHCI, xHCI, the e1000 and the
  rtl8139) have no detach yet, so a claim of their functions is still
  `EBUSY`.

**Testing:** `test-boot` has a second kernel-driven virtio-net function
(`vionet1`) that nothing plumbs. `detachtest` checks:
- The plumbed `vionet0`'s function and the virtio disk's are `EBUSY`.
- `vionet1`'s function, claimed, has no driver and `/dev/vionet1` is
  gone. When the claim ends both are back.
- Then uvnetd takes that function from the kernel driver to serve `ue1`,
  whose network's gateway answers ping, and once uvnetd ends `vionet1`
  is back.

## Multicast groups in the Ethernet DLPI provider (2026-12-01)

**Context:** dlether gave every group frame to every stream, and the
drivers took every group frame (the e1000's `MPE`, the RTL8139's open
filter). `DL_ENABMULTI_REQ` was refused.

**Decision:**
- **Per stream** (`net/dlether.c`): `DL_ENABMULTI_REQ` and
  `DL_DISABMULTI_REQ` take a group address, up to 16 per stream. A
  unicast or the broadcast address is `DL_BADADDR`, a 17th group
  `DL_TOOMANY`, and disabling one not enabled `DL_NOTENAB`. A frame for
  a group other than broadcast goes only to the streams that enabled
  it, or that are promiscuous (`DL_PROMISC_PHYS` or `DL_PROMISC_MULTI`).
  A stream's groups go when it closes.
- **To the driver:** a new optional hook, `de_multi`, is given the
  union of the streams' groups. It gets "every group" when a stream is
  promiscuous for groups or there are more than 64. It is called under
  `de_lock`, like `de_promisc`, so it may not wait. A driver without
  the hook must take every group frame; dlether filters for it.
- **e1000g** programs its multicast hash table (12 bits of the address
  for the 128-register table, 10 for the PCH parts' 32) and uses `MPE`
  only for every group. It writes RCTL only when `MPE` changes: after
  any write to RCTL, QEMU's e1000 holds incoming frames back for about
  a second, as an ethertest run that waited 300 ms showed.
- **The RTL8139** keeps its filter open (QEMU resets its ring on RCR
  writes) and has no hook. virtio-net in QEMU takes every frame until
  told otherwise, and the kernel's virtio-net driver has no control
  queue, so it has no hook either.
- `<sys/dlpi.h>` has `dl_enabmulti_req_t` and `dl_disabmulti_req_t`,
  in the kernel's and mlibc's copies, checked by abicheck.

**Testing:** ethertest, on each of the e1000e, the e1000 and the RTL8139
against vionet2 on QEMU's hub, checks:
- A stream that enabled a group gets its frame; another stream on the
  same device does not.
- A frame for a group no stream enabled does not come, nor one for a
  group disabled since.
- A stream promiscuous for groups gets them all.
- A unicast or broadcast address, and a group not enabled, are refused.

## A user interface's groups, to its device (2026-12-01)

**Context:** follows
[Multicast groups in the Ethernet DLPI provider](#multicast-groups-in-the-ethernet-dlpi-provider-2026-12-01)
for user Ethernet interfaces, whose device only their user driver can
set.

**Decision:**
- **The kernel side:** a user interface's `de_multi` hook records the
  groups (up to 64) or "every group", and tells the owner as it does
  for promiscuity (`POLLPRI`). `UETHER_GETSTATE` now returns
  `UETHER_ALLMULTI` and the groups (`us_nmulti`, `us_multi`). A new
  owner is always told the state as it stands.
- **uvnetd** gives the device the whole receive filter through its
  control queue: `VIRTIO_NET_CTRL_RX_PROMISC`,
  `VIRTIO_NET_CTRL_RX_ALLMULTI`, and `VIRTIO_NET_CTRL_MAC_TABLE_SET`
  with no extra unicast addresses and the groups. It sends each only
  when it changes, and sets all of them when it starts: QEMU's
  virtio-net begins promiscuous.

**Testing:** utiltest's `dlpromisc` enables a group on `ue0` for a
second while uvnetd runs with `-v`. uvnetd reports 0 groups at the
start, 1 while the stream has it, and 0 after it closes. The uvnetd
checks now wait for the previous uvnetd to exit (and so to give up the
function) before starting the next, rather than sleeping a second.

## Every network driver can let its function go (2026-12-01)

**Context:** follows
[A function taken from its kernel driver for a claim, and given back](#a-function-taken-from-its-kernel-driver-for-a-claim-and-given-back-2026-11-30),
where only virtio-net could detach.

**Decision:**
- **e1000g** (`e1000g_detach`):
  1. Its interface is unregistered (`EBUSY` while a stream has it).
  2. Its interrupts are masked and its receiver and transmitter
     stopped.
  3. Its interrupt is let go, and its report callout cancelled.
  4. Its thread is stopped.
  5. The device is reset (the PCH parts by their own sequence).
  6. Both descriptor rings and their buffers are unloaded from the
     IOMMU and freed, and its registers unmapped.
- **rtl8139** (`rtl_detach`) does the same with its single INTx line,
  its worker thread, and its receive ring and transmit buffers.
- **Unit numbers:** both drivers, like vionet, now keep their units in
  a table by number, so a driver that attaches again comes back under
  its old name.
- **Still `EBUSY`:** the disk and USB drivers (virtio's disk, NVMe,
  AHCI, xHCI). Letting them go means taking their disks away from the
  file systems and the block layer first.

**Testing:** a kernel self-test (`selftest_detach`) runs before the
process tests. It lets go of each e1000g, rtl8139 and virtio-net
function no stream has open (six on the self-test machine) and takes
it again, checking that the interface goes and comes back under the
same name. ethertest and fwdtest then pass on the re-attached drivers.

## The console lets a claimed display go (2026-12-01)

**Context:** the console item of
[Graphics: a privileged GPU process over a small kernel](#graphics-a-privileged-gpu-process-over-a-small-kernel-decided-2026-11-29).
The framebuffer console draws on the boot framebuffer, which lies in a
display function's BAR. A claim of that function (QEMU's VGA, or a
GPU) would have had the console and the claimant writing the same
memory.

**Decision:**
- **fbcons** records the framebuffer's physical range.
  `fbcons_within(base, size)` says whether a range overlaps it.
- **A claim** of a function with a BAR over the framebuffer first calls
  `fbcons_release()`, before the claim is made and outside every spin
  lock (the unmapping shoots down TLBs).
- **`fbcons_release()`:**
  - drops the console's mirror under printf's lock
    (`cons_unmirror`), so nothing is drawing once it returns;
  - unmaps the framebuffer;
  - says so on the consoles left: "the display is taken; the console
    goes on without it".
- **It is for good:** the display is not given back when the claim ends.
  The function is reset then, and the firmware's mode with it.
  Messages and panics go on on the serial line and into the message
  buffer.

**Not yet:** a console the GPU process draws for the kernel (its own
text layer), and taking the display back on a panic.

**Testing:** `fbtest` (in utiltest) is a user-mode display driver for
QEMU's standard VGA. It claims the function and finds the console's
message once in the message buffer. Through the Bochs interface (BAR 2,
mapped uncached) it reads the interface's identity and sets 640 by 480
at 32 bits. It draws a gradient into the framebuffer (BAR 0,
write-combining) and reads it back. After it lets go, the message is
still there only once.

## A cap on the DMA memory claims pin (2026-12-01)

**Context:** every page a claim allocates for its device is wired and
loaded into the IOMMU. A GPU process that kept allocating could pin all
of memory (the design's "pinned memory object, wired against the
pager").

**Decision:**
- **The system's cap:** every claim together may pin a quarter of the
  memory the page allocator manages.
- **A claim's own cap** is the system's, or lower if `PCIIOC_PINLIMIT`
  sets it (0 gives back the system's). A supervisor can hold a
  process's device to less.
- `PCIIOC_DMAALLOC` past either cap is `ENOMEM`. `PCIIOC_INFO` reports
  what the claim has pinned (`pi_pinned`) and may pin (`pi_pinlimit`).
- **Accounting:** the system's total is counted atomically, taken before
  the allocation and given back if it fails. A claim's total is counted
  under its lock. Freeing an allocation, or the claim's end, gives both
  back.

**Testing:** `pcitest` checks:
- The system's cap is at least 16 MB on the test machine.
- A claim held to 1 MB takes two allocations of 512 KB and is refused a
  page more. Freeing one lets it have that page. `pi_pinned` follows
  each step, and the cap goes back to the system's.

## Scattered DMA allocations (2026-12-01)

**Context:** a claim's DMA memory was one physically contiguous block,
4 MB at most. A GPU's buffers are far larger, and its own page tables
take each page's address, so they need not be contiguous.

**Decision:**
- **`PCI_DMA_SG`** in `pd_flags` asks `PCIIOC_DMAALLOC` for scattered
  pages, up to 256 MB.
  - Each page is allocated on its own, below the device's limit if it
    has one, and loaded into the function's IOMMU domain.
  - It counts against the pinned-memory caps like any allocation.
  - `pd_dva` is the first page's address.
- **`PCIIOC_DMAPAGES`** (`struct pci_iopages`) copies out each page's
  device address, as many as the caller has room for, and says how many
  there are. It also works for a contiguous allocation.
- **The claimant maps it as one range** at `PCI_MAP_DMA(id)`, and
  exports it like any allocation. A device map may now carry a page
  list (`dm_pages`). A segment on such a map keeps an offset into the
  object instead of a physical address, and a fault looks the page up
  in the list. Splitting and duplicating segments work unchanged. The
  list is freed only after the map is revoked, and faults check the
  revoked mark first.

**Not yet:** I/O virtual addresses. The IOMMU still maps each page at
its own address, so a device that wants one contiguous range for
something large still needs a contiguous allocation.

**Testing:** `pcitest` checks:
- 8 MB contiguous is refused, and 8 MB scattered below edu's 28-bit
  reach is given.
- The page list comes back whole, and partly into a smaller buffer.
  Every page is aligned, in reach, and distinct from its neighbour.
- A pattern written through the mapping into page 1000 is moved by
  edu's DMA, through its listed address, to page 2000, and read back
  through the mapping.

## A claim's line interrupt (INTx) (2026-12-01)

**Context:** stage 1 of the RV100 reference driver. A claim could take
MSI or MSI-X only, and the Radeon 7000 (RV100, QEMU's
`ati-vga,model=rv100`), like many older devices, interrupts on its
INTx line.

**Decision:**
- **`PCIIOC_IRQ`** gives the line to a function with neither MSI nor
  MSI-X, or to any claimant that asks with `PCI_IRQ_INTX`, which then
  comes back in `pq_flags`.
- **The handler** reads the function's interrupt status (PCI 2.3). If
  it is clear, the interrupt is another device's on a shared line.
  Otherwise the handler masks the line at the function (the command
  register's interrupt-disable bit), counts the interrupt for `read()`,
  and wakes `poll()`.
- **Unmasking is the claimant's:** `PCIIOC_IRQUNMASK`, once it has
  cleared the device's cause. The line is level-triggered, so unmasking
  it with the cause still there interrupts again at once. Because it
  stays masked between, no storm can build.
- **The command register** is now changed only under the claim's
  `po_irqlock`, since the handler sets bits in it. That covers
  `PCIIOC_ENABLE`, the INTx mask, and the teardown.

**Testing:** `pcitest` asks for edu's line although edu has MSI, and
checks:
- A raise is counted once, and nothing more comes while the line is
  masked.
- Unmasked with the cause still set, it interrupts again.
- With the cause cleared first and then unmasked, it stays quiet until
  the next raise.

## libgfx: what user-mode graphics drivers share (2026-12-01)

**Context:** stage 2 of the RV100 reference driver. Every GPU driver
will need the same things around its own device, and the RV100 driver
is to show the shape the Skylake one and later ones will take. So those
shared things are a library of their own, and each driver keeps only
its device's own work.

**Decision:** `usr/lib/libgfx` (`gfx.h`), a static library linked into
each driver:
- **The device** (`gfx_dev.c`): found by IDs or class, claimed (a
  kernel driver and the console let it go, as the kernel arranges),
  configuration reads, enabling, BARs mapped (uncached for registers),
  and 8-, 16- and 32-bit register accessors, and the watchdog.
- **DMA memory** (`gfx_dma.c`): contiguous or scattered, mapped, each
  page's device address kept (`gdm_pages`), exported as a descriptor,
  and the pinned-memory usage.
- **Interrupts** (`gfx_irq.c`): MSI, MSI-X or the line. A wait with a
  timeout returns each vector's count, a revoked claim is `EIO`, and
  the line is unmasked once its cause is cleared.
- **Timings** (`gfx_mode.c`): `struct gfx_mode`, its refresh rate, and
  the VESA DMT modes from 640 by 480 to 1920 by 1080. They are looked
  up by size and a nominal refresh within a hertz (the "72 Hz" mode is
  72.81).
- **EDID** (`gfx_edid.c`): a base block's header and checksum checked,
  then the vendor, product, serial, version, size and monitor name.
  The preferred mode is the first detailed timing. Every listed mode is
  kept: detailed, established and standard, the last two from the DMT
  table, with the standard timings' aspect ratios as version 1.3 and
  later define them. Extension blocks are not read.
- **I2C and DDC** (`gfx_i2c.c`): bit-banging over the driver's
  open-drain line callbacks, waiting for a slave that stretches the
  clock. It writes, then reads after a repeated start, with the last
  byte not acknowledged. The EDID read is at DDC's address, 0x50.
  Each GPU's DDC pins are its own, so the driver supplies them.

**Testing:** `gfxtest` (in utiltest) checks libgfx without a GPU:
- An EDID built in the test parses to its vendor, name, its preferred
  1920 by 1080 timing, and exactly its five modes. A bad checksum or
  header is refused.
- DMT lookups, including a nominal 72 Hz.
- I2C against a simulated EEPROM (a slave state machine driven by the
  line callbacks): the DDC read returns the EDID byte for byte, a read
  at an offset works, and an address no one answers is `EIO`.
- The device calls on edu: registers, contiguous and scattered DMA
  memory and their page lists, an export, the usage, MSI and the line
  waited for, the line unmasked, and the watchdog.

## rv100d: the RV100 reference driver (2026-12-01)

**Context:** stage 3 of the RV100 plan. Graphics are to be driven by
privileged user-mode processes over the kernel's PCI claims, and the
first real chip is to set the pattern the Skylake driver and later ones
follow. QEMU emulates an RV100 (`ati-vga,model=rv100`): its CRTC, DAC,
cursor, DDC lines and 2D engine, but no command processor, GART or 3D.

**Decision:** `usr/sbin/rv100d`, on libgfx, in parts each later driver
will have its own of:
- **The program** (`rv100d.c`): the chip found by its IDs (RV100 and
  R100) or named, claimed, enabled, its register BAR mapped uncached
  and VRAM write-combining, VRAM sized from `CONFIG_MEMSIZE` (within
  the BAR), the watchdog set and petted. It detaches once the display
  is up (`-f` not to), and writes a pidfile (`-P`).
- **DDC** (`rv100_ddc.c`): libgfx's I2C over the chip's GPIO pairs
  (output, input and output-enable bits; a line is pulled low by
  enabling its output at 0). Each pair is tried, VGA's first, since
  which has the display is the board's.
- **The pixel clock** (`rv100_pll.c`): the smallest post divider that
  keeps the oscillator in 125 to 350 MHz, the feedback divider rounded,
  programmed into the PPLL's third divider set with an atomic update.
  The reference clock is taken as 27 MHz and the reference divider as
  the BIOS left it (else 12), not read from the video BIOS.
- **The CRTC** (`rv100_crtc.c`): what it changes saved first and put
  back at the end (MMIO and PLL registers); the mode's timings (in
  8-pixel characters horizontally), 32 bits a pixel, two scanout
  buffers and the cursor's image laid out in VRAM; the DAC at 8 bits a
  gun with a ramp in its palette; flips by `CRTC_OFFSET` with the
  offset taken at vertical sync; the 64 by 64 two-colour cursor, its
  registers locked while they change and clipped off the top and left;
  and the vertical blank interrupt, acknowledged in the chip before the
  line is unmasked.
- **The 2D engine** (`rv100_2d.c`): solid fills and copies between or
  within buffers (overlapping ones from the far corner), each waiting
  for room in the 64-entry FIFO for all its writes first, and an idle
  wait that flushes the destination cache. Every wait is bounded; an
  engine that does not answer marks the driver hung and its operations
  fail.
- **The mode**: `-m WxH[@Hz]` from the EDID's list or DMT; else the
  preferred mode; else the largest listed one that fits (two buffers
  and the cursor in VRAM, the CRTC's limits, a PLL setting); else a
  standard 1024, 800 or 640 wide.
- Register offsets and fields come from the MIT-licensed `radeon_reg.h`
  (ATI and VA Linux), whose notice `rv100reg.h` carries; none from
  QEMU's sources.

libgfx gains `gfx_wc_flush()` (`sfence` on x86): CPU writes through a
write-combining mapping are sent on before the device reads them.
No kernel change, so no lock changes.

**Testing:** `rv100d -t` tests each part against the chip, and utiltest
runs it on QEMU's RV100 behind a fourth root port (`test-boot` adds
`-vga std` so the console keeps the standard VGA):
the chip and its VRAM; the EDID over DDC; the PLL's dividers for 65 MHz
(and none for 1 MHz); the mode, its CRTC registers read back; a 2D
fill and nothing beside it, copies between buffers and overlapping each
way, and 2000 fills through the FIFO, each checked in VRAM; the
cursor's image, position, clipping and colours; vertical blank
interrupts on the line (61 in about a second); ten flips, each at a
vertical blank; the CRTC put back as it was found; and no IOMMU faults.
All pass. Found in VGA mode, the CRTC's timing registers read as the
VGA CRTC's, not as written, so the restore check skips them then.
Without an IOMMU the claim cannot be enabled, and the check accepts
that.

## IPv6 host support (2026-12-01)

IPv6 has its own `/dev/ip6` STREAMS multiplexor alongside `/dev/ip`.
Both attach to the same Ethernet DLPI providers through separate SAP
bindings. The IPv6 module syncq serializes its upper and lower
procedures, including link state and pending configuration requests.

1. **Ethernet and unicast echo.** Bind EtherType 0x86dd after linking
   a DLPI stream. Configure one static unicast address per lower link
   through a root-only bring-up ioctl. Validate the IPv6 base header
   and ICMPv6 checksum, then return a matching echo reply to the source
   MAC on the ingress link. This direct reply is for the controlled
   local-link test with the peer's MAC already known. The QEMU test
   checks the wire reply, Ethernet padding, malformed requests and
   unlink. Keep the bring-up ioctl in the source tree with the test
   until address configuration has a stable interface.
   [RFC 8200](https://www.rfc-editor.org/rfc/rfc8200),
   [RFC 4443](https://www.rfc-editor.org/rfc/rfc4443),
   [RFC 2464](https://www.rfc-editor.org/rfc/rfc2464).
2. **Addresses and Neighbor Discovery.** Add loopback, scoped link-local
   addresses, prefixes and static routes. Join solicited-node groups
   through DLPI, implement Neighbor Solicitation and Advertisement,
   Duplicate Address Detection and neighbor cache timers. Send echo
   replies through route lookup and neighbor resolution. Verify with a
   peer that starts without a neighbor entry and separately with a
   conflicting address.
   [RFC 4861](https://www.rfc-editor.org/rfc/rfc4861),
   [RFC 4862](https://www.rfc-editor.org/rfc/rfc4862).

   The first step within this stage keeps one explicitly configured
   address per Ethernet link. Attach joins the all-nodes and
   solicited-node Ethernet groups through DLPI, sends one Duplicate
   Address Detection probe, and waits one second before enabling the
   address. A conflicting solicitation or advertisement fails attach
   with `EADDRINUSE`. A failed attach after binding requires a fresh
   DLPI stream. Active addresses answer Neighbor Solicitations, including
   probes from a peer performing Duplicate Address Detection.

   Echo replies use the longest matching connected or static prefix.
   Attach can specify a prefix length and accepts the earlier request
   format with a /64 prefix. Private route ioctls add and remove routes
   keyed by link and prefix. Link-local destinations use the ingress
   link as their scope, and link-local sources stay on that link.
   Gateway addresses are on-link for the selected interface.
   Neighbor caches are per link, limited to 32 entries, and hold the
   newest outbound datagram per unresolved next hop. The cache retries
   multicast solicitations, confirms reachability from solicited
   advertisements, and probes stale entries in unicast after use.
   Route changes discard waiting datagrams. Unlink cancels cache timers
   and discards the link's routes and neighbors. The QEMU peer exercises
   cold resolution, a lost solicitation, cache reuse and reply delivery
   through a distinct Ethernet gateway.

   The node-local `::1` route works before any lower link is configured.
   A privileged upper stream binds ICMPv6 with the private
   `IP6_BINDPROTO` ioctl and writes complete IPv6 echo datagrams with both
   endpoints set to `::1`. Local input checks the base header and checksum
   and delivers the request and its reply as datagrams to the bound
   upper streams. Loopback bypasses the Ethernet route, neighbor cache
   and DLPI queue. The STREAMS single-message limit bounds writes.
   The same echo builder handles loopback and Ethernet requests.
   A physical interface cannot claim `::1`.
   [RFC 4291](https://datatracker.ietf.org/doc/html/rfc4291#section-2.5.3).
3. **Routed host traffic.** Add Router Solicitation and Advertisement,
   SLAAC, default-router selection and lifetimes, Packet Too Big and
   path MTU handling, extension header processing and bounded fragment
   reassembly. Exercise off-link traffic through a test router, route
   expiration and MTU changes.

   Once an Ethernet address passes DAD, the host sends up to three
   Router Solicitations to `ff02::2`, starting after a random delay
   of at most one second. A valid advertisement with a nonzero router
   lifetime stops retries. Advertisements from link-local sources can
   update the outbound hop limit and add or refresh one of eight
   default-router entries per link. A zero lifetime or a Neighbor
   Advertisement demoting the router removes the entry. Connected and
   static routes take precedence. Default-router selection prefers a
   usable neighbor entry and rotates among unconfirmed routers.
   Lifetime is checked at lookup and again before releasing a datagram
   queued for neighbor resolution. The wire test covers solicitation,
   invalid advertisements, expiry, withdrawal and demotion.
   [RFC 4861](https://datatracker.ietf.org/doc/html/rfc4861#section-6.3).

   Prefix Information's on-link and autonomous bits update separate
   tables. An on-link advertisement supplies a scoped connected prefix
   until its valid lifetime ends. Zero lifetime withdraws that prefix.
   An autonomous /64 can add an address using a randomized interface
   identifier, shared for the duration of the Ethernet attachment.
   Automatic addresses share one solicited-node multicast membership
   and each passes its own DAD check. The privileged `IP6_IFAUTO`
   ioctl bootstraps an Ethernet link with a generated `fe80::/64`
   address. A manually configured address can also bootstrap the link.
   Preferred and valid lifetimes are independent. Deprecation preserves
   local delivery until the valid lifetime ends. Unauthenticated
   advertisements obey the
   two-hour rule for reducing an existing address's valid lifetime.
   The link bounds each table at eight entries and reuses expired slots.
   The output path rechecks the address and route when a queued datagram
   leaves neighbor resolution.
   [RFC 4862](https://datatracker.ietf.org/doc/html/rfc4862#section-5.5.3)
   and [RFC 5942](https://datatracker.ietf.org/doc/html/rfc5942).

   An Ethernet Router Advertisement can set the link's outbound MTU
   between 1280 and 1500 bytes. Path MTU estimates are separate and keyed
   by egress link, source, destination and next hop. Each link keeps a
   bounded history of packets larger than 1280 bytes for up to a minute.
   Packet Too Big feedback must quote a recent send, including at least
   eight bytes after the base header. Matching accounts for changes to
   Hop Limit and Traffic Class in transit. A valid report can lower the
   path estimate for ten minutes. Output uses the smaller of the link
   MTU and the path estimate and fragments locally generated echo replies
   after neighbor resolution. The QEMU test reconstructs the transmitted
   fragments and checks their checksum, path isolation and MTU changes.
   [RFC 8201](https://datatracker.ietf.org/doc/html/rfc8201) and
   [RFC 8200](https://datatracker.ietf.org/doc/html/rfc8200#section-4.5).

   Local ICMPv6 input walks bounded Hop-by-Hop, Destination Options and
   Routing headers before validating the upper-layer checksum. The host
   skips optional unknown options and reports Parameter Problem for
   options that request it or an unsupported routing type with segments
   remaining when it can identify the invoking ICMPv6 query.
   Ethernet unicast reassembly keys queues by ingress link, source,
   destination and identification. It permits out-of-order input and
   uses the offset-zero fragment's header. Limits are 32 queues and
   256 KiB of stored data across the stack, with 64 fragments per queue.
   An overlap invalidates the set for its remaining 60-second lifetime.
   Atomic fragments bypass the queues, and all fragmented Neighbor
   Discovery is discarded. A rate-limited Time Exceeded message can
   quote the first fragment of an expired ICMPv6 query.
   [RFC 8200](https://datatracker.ietf.org/doc/html/rfc8200#section-4),
   [RFC 6946](https://datatracker.ietf.org/doc/html/rfc6946) and
   [RFC 6980](https://datatracker.ietf.org/doc/html/rfc6980).
4. **IPv6 sockets.** Carry IPv6 addresses through TPI and sockfs, expose
   `AF_INET6` with scope IDs, and bring up UDP before TCP. Define
   `IPV6_V6ONLY` and IPv4-mapped address behavior with the socket ABI.
   Verify loopback, on-link and routed traffic, plus dual-stack binding
   and IPv4 regressions.
   [RFC 3493](https://www.rfc-editor.org/rfc/rfc3493).

   `AF_INET6` datagram sockets use `/dev/udp6`, with an IPv6 stream
   linked below it by `netcfg plumb`. The IPv4 and IPv6 providers share
   the UDP endpoint and TPI code and have separate port spaces and
   module syncqs. IPv6 binds and transmits unicast addresses.
   `IPV6_V6ONLY` is enabled and disabling it returns `EINVAL`.
   Link-local socket addresses carry the Ethernet link's IPv6
   multiplexor ID as their scope. The IP layer handles local delivery,
   source selection, routing, neighbor resolution and fragmentation.
   It validates the UDP length and mandatory checksum before delivering
   incoming datagrams. The TPI address layout uses mlibc's existing
   `sockaddr_in6` and is checked by the ABI audit.
   `AF_INET6` stream sockets use `/dev/tcp6`, also linked by
   `netcfg plumb`. The providers share the TCP state machine and TPI
   requests, with a separate module claim, timer and port space per
   family. The IPv6 provider is unicast-only and enforces
   `IPV6_V6ONLY`. Connection and listener lookups include the link
   scope of link-local addresses. Socket name and accept queries use
   the provider's address family. IPv6 validates the TCP header and
   pseudo-header checksum after parsing extension headers and
   reassembling fragments. It selects the source before checksumming
   outbound segments. TCPv6 advertises and caps its MSS at 1220 bytes
   and uses that default when the peer omits its MSS, keeping data
   segments within the IPv6 minimum MTU.
   [RFC 9293](https://datatracker.ietf.org/doc/html/rfc9293#section-3.7.1).

   Closed UDPv6 ports return ICMPv6 Port Unreachable using the
   existing IPv6 error rate limit. Local delivery reports the same error
   directly to a connected sender. Incoming Destination Unreachable,
   Time Exceeded and Parameter Problem messages must pass the ICMPv6
   checksum and quote a packet sourced by the local address. The
   transports match addresses, scope and ports. UDP reports the error
   to connected sockets through `SO_ERROR` or receive. TCP also checks
   that the quoted sequence is in flight. Refusal and policy errors can
   fail an active open. Other TCP errors are recorded for retransmission
   timeout, and successful acknowledgment clears them. Packet Too Big
   continues to use IPv6's separate send-history checks.
   [RFC 4443](https://www.rfc-editor.org/rfc/rfc4443.html#section-3) and
   [RFC 9293](https://www.rfc-editor.org/rfc/rfc9293.html#section-3.9.2.2).

5. **System integration.** Add interface, route and diagnostic tools,
   resolver and startup configuration. Test boot and operation on QEMU
   and physical Ethernet. IPv6 forwarding is a separate router-mode
   milestone.

## PCI claim IOVAs and the RV100 PCI GART (2026-12-01)

`PCI_DMA_IOVA` adds a contiguous I/O virtual address range to a
`PCI_DMA_SG` allocation. VT-d selects a free page-aligned range in
the function's domain below the inclusive device limit, capped below
the PCI interrupt aperture. The backing pages can come from anywhere
in managed RAM. `PCIIOC_DMAPAGES` reports device addresses, while CPU
and exported mappings still use the backing page list. Identity DMA
allocations keep their device addresses. VT-d checks for overlap with
existing translations, and identity loads cannot overwrite an alias.
An allocation is pinned until its IOVA is unmapped and the IOTLB is
invalidated. Failed allocation and failed ioctl copyout release the
range and page charges.

`rv100d -g` programs a PCI GART aperture of 4 MiB outside the GPU's
VRAM range. Both the page table and its backing store are pinned in
the claim's VT-d domain. The GPU table holds one little-endian 32-bit
IOVA per 4 KiB page and stays fixed while enabled. The driver saves the
GART registers, checks enable by reading them back, and disables
translation before freeing either allocation. If the hardware cannot
be quiesced, closing the claim blocks DMA before the kernel frees it.
AGP programming and GPU command submission are outside this stage.

`pcitest` uses the QEMU EDU device for real DMA through the aliased
range, checks address limits, failure rollback and reuse, and verifies
that DMA faults after free. `rv100d -t` checks the PTEs and pin
accounting in QEMU. GPU translation itself requires a physical PCI
Radeon because QEMU's RV100 has no GART.
[Linux R100 PCI GART reference](https://code.googlesource.com/linux/torvalds/linux/%2B/4bf54e47525dcacd4c6cdd97fb5902592414dd7a/drivers/gpu/drm/radeon/r100.c#645).

## The kernel console on a lent display, and panics shown there (2026-12-01)

**Context:** with graphics driven from user mode, the kernel console
had the boot framebuffer only until a driver claimed the device behind
it (`fbcons_release`), and nothing after: a panic on a machine whose one
display a driver owns could not be read. The kernel knows no chip, so
it cannot set a mode or flip a buffer itself.

**Decision:** the driver lends the console a display, and tells the
kernel how to show it.
- **`PCIIOC_CONSOLE`** (`struct pci_iocons`, `<sys/pciio.h>`): a 32-bit
  framebuffer in one of the claim's memory BARs (offset, width, height,
  pitch, the shifts of red, green and blue), and up to eight register
  writes (`struct pci_ioreg`: BAR, offset, value, and a mask for a
  read-modify-write) that put it on the screen. Checked against the
  BARs, and only while the function decodes memory. One claim has the
  console at a time (`EBUSY`, by compare-and-swap); a width of 0 takes
  it back, and so does the claim's end, first, before decoding goes
  off and the function is reset. `PCI_CONS_SHOW` makes the writes at
  once too.
- **`fbcons`** keeps two displays, the boot one and the lent one, and
  draws on the lent one while there is one. Its character grid is in
  RAM, so a change of display is every cell drawn again, under the
  print lock (`cons_locked`, which replaces `cons_unmirror`). Taken
  back, the console returns to the boot display if it still has it.
- **At a panic**, `cnpanic` (after the other processors stop) asks each
  console device to show itself: `fbcons` makes the lender's register
  writes through an uncached kernel mapping, taking no lock. The panic
  message is drawn as any other output.
- **`uadmin(A_DUMP)`** (5, System V's number), for the superuser, panics,
  and `/sbin/uadmin cmd fcn` makes the call: a way to see the panic path
  on purpose. `A_DUMP` is in mlibc's `<sys/uadmin.h>` and abicheck.
- **`rv100d`** lays out a third buffer of the mode for the console
  (before the cursor's image) and lends it once the display is up. Its
  writes: `CRTC_OFFSET` to that buffer (taken at the next vertical
  sync), and the display's blanking, sync-disable, request-disable and
  cursor-enable bits cleared. It takes the buffer back before it puts
  the CRTC back. libgfx has `gfx_console_lend` and
  `gfx_console_reclaim`.

Lock order: `po_lock`, then `hat_klock` (mapping the display) and
`prf_lock` (changing it), as `lock-order.md` says.

**Testing:**
`rv100d -t` lends its third buffer with `PCI_CONS_SHOW` and checks the
CRTC then shows it (its offset, the display on, the cursor off), that
the kernel has drawn the console there (no pixel of a mark it left, text
from a line written to `/dev/console`), that a second lend is `EBUSY`,
and that once taken back the buffer is not drawn on. `make
test-gpupanic` boots the normal image with QEMU's RV100 beside the
standard VGA, logs in on the serial console (`tools/condrive`, which
gains `detach` to leave a halted guest running), starts `rv100d`, and
panics with `uadmin 5 0`; QEMU's `screendump` of the RV100 then must be
the console's colors and hold its text (`tools/fbcheck`), and shows the
panic message at the bottom of the console's last screen. It is in
`test-all`. `test-boot`, `test`, `test-console`, `test-fault`,
`test-apfault` and the Clang `WERROR` build pass.

## Intel AC’97 and HDA boot playback (2026-12-02)

Intel ICH AC’97 and Intel HDA attach through the PCI driver table.
AC’97 resets the primary link, identifies the codec through its native
mixer ports and uses the PCM-out bus master. HDA detects codec addresses
after link reset and uses immediate commands to identify codecs and
find a stereo analog path from a line-out, speaker or headphone pin to
a DAC. The route can pass through selectors or mixers.

`audiotest` is a boot-time probe that runs after device configuration
and halts after playback. Each device plays a 1 kHz tone for about a
quarter of a second at 48 kHz with 16-bit stereo PCM. The drivers use
a low DMA allocation for their own descriptor format and poll bounded
completion waits. The controller stops and bus mastering is disabled
before the buffer is reclaimed. Enumeration and the probe run serially
during boot. The public audio interface remains a separate decision.

`make test-audio` runs both controllers in QEMU and verifies that each
WAV capture contains the expected frequency in both channels.
`QEMU_HDA=intel-hda` selects the ICH6 model in place of the default ICH9.
[ICH AC’97 data sheet](https://www.alsa-project.org/files/pub/datasheets/intel/29065503_801_AC97.pdf) and
[Intel HDA specification](https://www.intel.com/content/dam/www/public/us/en/documents/product-specifications/high-definition-audio-specification.pdf).

## USB Audio Class 1 boot playback (2026-12-02)

USB Audio Streaming interfaces are examined for a full-speed, 48 kHz,
16-bit stereo PCM OUT alternate setting. The driver accepts a single
synchronous or adaptive endpoint with a 1 ms service interval. It sets
the rate through the endpoint's sampling frequency control when the
format advertises more than one rate. A normal boot reports the
interface and leaves its zero-bandwidth setting selected.

On an `audiotest` boot the xHCI initial scan configures the endpoint,
selects the playback alternate and queues 250 isochronous OUT packets
before starting the ring. The packets carry the shared 1 kHz tone and
a silent tail. Each packet requests a transfer completion. The
controller's probe owns the pipe until it stops and drops the endpoint
and returns the interface to alternate zero. The ring and buffer stay
pinned if endpoint removal is uncertain. A confirmed slot disable can
then free them. Command completions are matched to their command TRBs.

`make test-audio` checks the USB waveform alongside AC’97 and HDA.
The test runs the QEMU USB audio device on xHCI and checks the captured
1 kHz waveform in both channels.
[USB Audio Class 1](https://www.usb.org/sites/default/files/audio10.pdf),
[USB Audio Data Formats](https://www.usb.org/sites/default/files/frmts10.pdf)
and [xHCI specification](https://cdrdv2-public.intel.com/625472/625472_xHCI_Rev1_2b.pdf).

## S-PF stateless packet filtering (2026-12-02)

S-PF is an original MIT-licensed filter for the IPv4 and IPv6 STREAMS
multiplexors. IPFilter 5.0.6 is a reference for STREAMS integration.
The policy uses PF-style last-match rules with `quick` and follows
NPF's split between userland rule parsing and kernel evaluation. One complete,
versioned ruleset is installed by the superuser with `I_STR` on
`/dev/ip`. `spfctl(8)` checks files, loads them, shows verdict counts,
and disables the filter. Boot starts with filtering disabled.

Ingress filters host datagrams after reassembly and IPv4 transit
datagrams before forwarding. Egress filters before handing datagrams to
ARP or Neighbor Discovery and before source fragmentation. Transit
fragments need an explicit fragment pass on both hooks. Locally
delivered traffic is evaluated for both directions against one
ruleset. IPv6 control traffic sees the policy, including directly
transmitted Neighbor Discovery packets. A queued datagram retains its
admission verdict until it is sent or discarded by neighbor resolution.
The link selector distinguishes local delivery from an external link.
Per-interface rules need a stable identity available to both IP families.

Readers pin immutable rules under the short `spf_lock`, evaluate
outside it with bounded packet reads, and atomically count the decisive
verdict. The two IP families can pin separate snapshots. Four static
slots cover the published ruleset, up to two older readers, and a
replacement. This keeps allocation and reclamation out of the packet
path and makes replacement atomic for both families. A packet that
traverses separate ingress and egress hooks can observe a policy
replacement between them.

See [S-PF connection tracking](#s-pf-connection-tracking-2026-12-02)
for the extension to stateful rules and combined path evaluation.

## S-PF connection tracking (2026-12-02)

`pass ... keep state` opts a TCP or UDP rule into state. Track full
unicast endpoint pairs with each endpoint's IP attachment identity,
using the current multiplexor ID or zero for local delivery. The
reverse flow uses the reverse attachment pair. Asymmetric routing
therefore needs independent policy. The state records which hooks
requested it, authorizing the reverse traffic at the corresponding
reverse hooks. Complete IPv4 transit and loopback paths evaluate both
directions against one snapshot and commit state only if both pass.
A routed packet too large for its outgoing MTU with DF set can
elicit an ICMP error if policy allows it and leaves state untouched.

Each policy slot has one 128-set, four-way table for each address
family. SipHash keys the set selection. Packet readers examine at
most four entries. They recycle expired entries on lookup and leave
live entries in place when a set fills. A full set drops new packets
that require a state. The family's IP syncq serializes that table.
A writer initializes both tables only in a reserved, unpublished slot,
after dropping `spf_lock`. A valid reload or disable therefore
retires all previous states. An invalid load preserves the active
configuration and its states.

UDP validates datagram length and checksum, including IPv4's optional
zero checksum. TCP validates lengths and checksums, follows the
three-way handshake, bounds sequence numbers and acknowledgments by
observed traffic and advertised windows, and tracks SYN window scale,
FIN and RST. TCP simultaneous open and data-bearing SYNs require
ordinary pass rules. ICMP errors still use policy. There is no state
lookup for unassembled fragments. NAT remains a separate stage.
[RFC 9293](https://www.rfc-editor.org/rfc/rfc9293.html),
[RFC 7323](https://www.rfc-editor.org/rfc/rfc7323.html),
and [RFC 5961](https://www.rfc-editor.org/rfc/rfc5961.html).

## Ksenon Issue 6 utility additions (2026-12-02)

Ksenon supplies `cksum`, `pathchk`, `logname`, `link`, and `unlink`
in both its Linux build and Belka's root image. This updates the
[small-utility decision](#cron-and-the-small-utilities-2026-11-29):
the checksum implementation is original MIT-licensed code using
the Issue 6 CRC and length encoding.

`pathchk -p` uses the portable filename character set and minimum
limits. Its default checks use pathname lookup and the containing
directory's name limit. For a missing suffix, the last available
directory limit applies. `logname` uses mlibc's login lookup.
`link` and `unlink` invoke their namesake interfaces directly.

[Issue 6 cksum](https://www.gaertner.de/~neitzel/susv3/utilities/cksum.html)
and [Issue 6 pathchk](https://www.cs.york.ac.uk/rts/docs/posix1-2003-version/c033.pdf#page=735).

## File identification, calculator, and compilation commands (2026-12-02)

The root image installs FreeBSD's vendored file 5.46, libmagic, and
bc 7.1.0. A host build of the matching magic compiler generates the
database. Libmagic's gzip support uses the zlib already in the tree.
The library, headers, database, and manuals are installed together.
The file front end retains its FreeBSD vendor options, including
MIME output for `-i`. Issue 6 uses that option for file mode tests.
[Issue 6 file](https://www.cs.york.ac.uk/rts/docs/posix1-2003-version/c033.pdf#page=482).

The bc build uses its built-in input reader and embeds the standard
math library. It needs no editline or message catalog tools.
`time` uses the monotonic clock and the reaped child's CPU usage.
The native compiler package enables `c99` on the image. Its wrapper
selects ISO C99 and makes `-U` take precedence over `-D`. The SDK
supplies the default yacc entry points in `liby.a`.

[Issue 6 time](https://mirror.math.princeton.edu/pub/oldlinux/Linux.old/Ref-docs/POSIX/susv3/utilities/time.html)
and [Issue 6 c99](https://www.gaertner.de/~neitzel/susv3/utilities/c99.html).

## Terminal and encoding utilities (2026-12-02)

- Import FreeBSD's permissively licensed `tabs`, `mesg`, `ctags` and
  traditional and Base64 encoders. Wire `tabs` to the installed terminfo
  database. Install the commands, manual pages and redistribution notices
  in the base image.
- Use the terminal's other-write bit for `mesg y` and clear both
  group-write and other-write on `mesg n`. Belka PTYs inherit the
  creating user's group. This lets users accept messages across groups
  while keeping `write` unprivileged. `write` selects a live terminal
  owned by the recipient through the system utmpx database.
- Install `newgrp` as a static setuid-root program. Use the real user's
  account and group membership for authorization. Group passwords are
  unsupported. A denied request still starts the caller's shell with the
  original group IDs. Drop the elevated user ID before setting up or
  executing the shell.
- Decode to the pathname carried in the header or selected by `-o`.
  Apply the encoded access mode to a regular output file after a
  successful decode. Support the Issue 6 `/dev/stdout` convention.

## Display-only VT-d units started at claim (2026-12-05)

- Leave a DMAR unit whose scope is only display functions off at boot.
  Firmware hands the display to the OS with an RMRR over its stolen
  memory and page table (a gigabyte or more on Skylake). Turning the unit
  on at boot buys nothing while the GOP framebuffer is all that runs.
- Start it at the first claim of one of its functions
  (`pci_md_iommu_claim`, from `pciu_open`), under the mutex
  `vtd_late_lock`: root and context tables, a domain per function, the
  RMRRs identity-mapped, translation on, then interrupt remapping when
  the boot units have it. It stays on after the claim ends, so the
  function is never again unremapped.
- Refuse to start it, leaving the claim unremapped and so unable to
  `PCIIOC_ENABLE`, when any RMRR page lies in managed memory. The
  firmware reserves stolen memory, so this is a backstop.
- Load RMRRs in 2 MB pieces, each one under the domain's spin lock, and
  undo a partial load on failure. A gigabyte RMRR loaded under one hold
  would keep interrupts off for far too long.
- `gfxtest PATH` claims one function and checks it: remapped DMA and
  interrupts, enable, a register map, a scattered IOVA allocation below
  4 GB, an MSI, and no faults after a second. utiltest runs it against
  the RV100 under QEMU (one INCLUDE_ALL unit). The deferred path itself
  is checked on the Skylake NUC, where the graphics unit is display only.

## XFS V4 read-only reader: the Stage 1 gaps (2026-12-06)

Closes the reader gaps against the Stage 1 exit gate in
[xfs-v4.md](xfs-v4.md#integration-stages), which records the details.

- **Fixtures.** `tools/mkxfs-test.sh` gets holes, several extents and a
  600-extent B+tree data fork from the prototype file, because stock
  `mkfs.xfs` copies holes. A short last AG comes from `-d agsize=120m`
  on the 400 MiB image. Shapes a prototype cannot express are made with
  `xfs_db -x` from the same xfsprogs: an unwritten extent, a socket,
  and attributes in each layout. `xfs_repair -n` must accept the image
  before deliberate damage is added. Both are stock binaries the user
  has installed, run on disposable images as oracles; nothing is
  downloaded or built from GPL sources.
- **Special inodes.** Device, FIFO and socket inodes use the device fork
  format, with no data blocks and zero size. A device number is split
  14/18 bits into major and minor, as observed from stock prototype
  entries, and reaches `getattr` as `va_rdev`. Device nodes on XFS do
  not open a device (`ENXIO`), because Belka has no specfs for disk file
  systems and reaches devices through devfs. FIFOs open through fifofs,
  and `VOP_ACCESS` refuses write access with `EROFS` only for regular
  files, directories and symlinks.
- **Lookup.** `xfs_lookup` follows the hash index of block, leaf and
  node directories and checks what it touches: hash order, stale
  counts, node levels and child ranges, and that each probed address
  lands on a live entry whose name has the indexed hash. A bad index is
  `EIO`, not a fallback to scanning. `readdir` keeps the linear walk,
  which yields offset-ordered cookies.
- **Attributes.** Attribute forks are parsed read-only (short form,
  leaf, node, remote values), and inodes with attributes are no longer
  refused. Access control lists are permission inputs Belka does not
  evaluate yet, so an inode with an access list (`SGI_ACL_FILE` in the
  trusted namespace) returns `EOPNOTSUPP`. The value encoding is left
  until a documented source for it is found. Default lists are
  accepted because a read-only mount creates nothing.
- **Device-number headers.** mlibc now installs Belka's `<sys/mkdev.h>`
  and a `<sys/sysmacros.h>` that includes it, both with the kernel's
  layout (major in the high 32 bits, minor in the low 32). Before, the
  sysroot had neither header, and the generic `<bits/sysmacros.h>` uses
  Linux's encoding. The userland compat header includes `<sys/mkdev.h>`
  instead of keeping its own copy. ksenon-utils keeps its platform
  functions. The XFS test checks the raw `st_rdev` and the major and minor
  that `stat` and `ls -l` decode.
- **Gate checks.** The console test runs thirteen mutating commands and
  requires `EROFS` from each one. Each command runs in its own subshell,
  because a failed redirection on a special builtin ends the shell. No
  installed utility maps files, so `usr/tests/maptest` checks read-only
  mappings. It goes on the V4 images rather than the root image, so
  running it also covers exec from XFS. It is one of the ordinary
  user-mode test programs and is also copied to the ext2 test images.

## XFS V4 recovery on request at mount (2026-12-06)

A read-only XFS mount replays a dirty journal only when the mount asks
for it with `-o recover`. Details are in
[xfs-v4.md](xfs-v4.md#mount-time-recovery).

- **Opt-in replay.** Recovery writes to a volume that was offered
  read-only, so it is never implicit. A dirty journal without the
  option refuses the mount and names the option on the console.
- **Mount data ABI.** The option travels in the existing mount data
  argument as `struct xfs_mount_data` (version and flags), which the
  kernel and mlibc both define and `tools/abicheck` compares. The
  kernel reads the data argument only for `xfs`. It rejects an unknown
  version, an unknown flag or a wrong size with `EINVAL`, so later
  versions can add fields.
- **Claims.** The mount gives up its ordinary device claim while
  recovery holds the exclusive one, then reclaims it. A competing
  claimant in that window makes the mount fail cleanly.
- **Limitations.** Torn journal records, free-space trees past three
  levels and extent-free intents too large for one journal record are
  documented V4 driver limitations, not open work. Recovery refuses
  them before writing any home metadata.
- **Stock-image gate.** `make test-xfs` recovers stock `mkfs.xfs` images
  that `xfs-logcheck --inject-crash` has made dirty, and
  `tools/xfs-crash-test.sh` cuts power at every write of that recovery
  with QEMU's `blkdebug`. Every copy must then finish recovery, pass
  `xfs_repair -n` and match an uninterrupted recovery outside the
  journal. The cut is a write failure that persists until the next
  boot, so the device keeps exactly the writes before it. Unflushed
  writes are never lost, so the sweep complements the kernel self-test,
  which models a volatile cache.
- **Inode flags in orphan reclaim.** Reclaim accepts every inode flag
  except realtime, and clears the flags of the inode it frees.

## XFS V4 writer: an opt-in gate and synchronous commits (2026-12-06)

The [ordinary V4 write profile](#ordinary-xfs-v4-writes-2026-12-08)
supersedes the mount gate below.

Stage 3 starts behind an explicit mount option. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-the-gate-and-live-commits).

- **Gate.** `-o writer` (`XFS_MOUNT_WRITER` in `struct xfs_mount_data`)
  mounts a stock V4 volume read-write with the unfinished writer. A
  plain read-write mount still refuses and names the option, until the
  Stage 3 exit gate passes and exported writes are enabled for the
  whole supported profile. Operations not yet written fail with
  `EOPNOTSUPP` on a writer mount and `EROFS` on a read-only one.
- **Synchronous commits first.** Each transaction appends one
  checkpoint whose tail is itself, flushes it, writes its home metadata
  and flushes again before the next. No reservation or tail-pushing
  machinery is needed yet, and every crash point leaves either the
  previous state or a journal that replays to the new one. Batching and
  delayed home writes are later optimizations measured against this.
- **Inode items.** Inode cores are logged as Linux inode items naming
  an 8 KiB inode cluster counted from the 64-inode chunk, rather than as
  buffer items that could overlap differently shaped inode buffers. The
  cluster shape is the one expected of stock V4 writers; a Linux replay
  of a Belka commit, a manual check, confirms it. Counting from the
  chunk needs the inode-alignment feature, which the writer mount
  requires.
- **Unpublished bodies.** A crash between a record's body flush and its
  header write leaves new-cycle sectors past the head. The mount's
  clean check and recovery's fallback accept them within one record's
  span. A published record with a damaged body is still refused.
- **Truncation (added the same day).** Shrinks commit the size first and
  then free one extent per transaction; grows free post-EOF blocks and
  zero the old last block before committing the size. Either way a crash
  leaves at most blocks past the end of file. Frees edit free-space
  B+tree records in place, at any depth, and log the superblock even
  with lazy counters. A free that needs a split or a join, and any
  B+tree data fork, fail with `EOPNOTSUPP` until allocation brings them.
  A per-inode rwlock now orders truncation against reads.
- **Stale journal sectors.** Recovery and the writer's open restamp
  unpublished sectors past the head with the previous cycle, and flush,
  before they write. A record written at the head would otherwise leave
  them just past its end, where a head search reads them as the newest
  lap and finds two heads, or, on a stock kernel, backs up over the new
  record.

## S-PF at boot (2026-12-06)

`/etc/rc.d/spf` loads the S-PF policy named by `spf_rules`
(`/etc/spf.conf`) when `rc.conf` sets `spf=YES`. It is ordered
before `network`, so no interface is attached or addressed without the
policy. The default is `spf=NO`: S-PF still starts disabled.

- The script checks the file with `spfctl check` before loading it. A
  policy that fails its check is not loaded. At boot the filter then stays
  disabled and the script fails. A reload keeps the policy already loaded,
  as the kernel does for an invalid replacement.
- `stop` disables the filter, `status` runs `spfctl status`, and
  `check` and `reload` are extra commands. No process is involved,
  so there is no pidfile.
- The shipped `/etc/spf.conf` is a host policy: `default block`, loopback
  passed, outbound TCP and UDP with state, DHCP's broadcasts by
  stateless rules after the UDP rule (state follows unicast flows only),
  ICMP out and its replies and errors in, all ICMPv6, and SSH in.
- The test image boots with `spf=YES` and the shipped policy, so the boot
  and utility tests run under it. utiltest checks the ordering, the boot
  load, and each of the script's commands.

## S-PF states across reloads (2026-12-06)

This revises parts of
[S-PF connection tracking](#s-pf-connection-tracking-2026-12-02).

- A valid load carries each live state into the new slot when the new
  policy still passes the state's opening packet with `keep state`, at
  each hook that kept it. Its rule numbers are renumbered, and hooks
  passed without `keep state` go back to the policy. A blocked hook, or
  no hook left keeping it, ends the state. Under `default block`, a
  reload no longer cuts every established connection, including an SSH
  session that runs `/etc/rc.d/spf reload`. Disabling the filter, or a
  policy without `keep state`, still ends every state. An invalid load
  changes nothing.
- The load's ioctl runs in the IPv4 syncq, so IPv4 states are carried
  during the load. The IPv6 table belongs to the IPv6 syncq, so the new
  slot holds a reference to its source (`sp_carry6`). The first IPv6
  packet carries them before it is evaluated. A second load before
  that inherits the same source, so only one old slot is held for it
  and the four slots still suffice.
- A `keep state` rule passes matching traffic that is not a unicast flow
  without a state: broadcasts, multicasts and the unspecified address.
  Previously it dropped them. Packets without ports, or with port 0,
  are still dropped.
- When a new flow's set is full, the half-open TCP entry nearest expiry
  gives way to it. Established and UDP entries are never displaced, so
  a SYN flood on a passed port cannot crowd out established flows.
- A TCP reset is accepted anywhere from the last acknowledged sequence
  number to the end of the sender's data, and its ACK anywhere in the
  same span of the other side's data. Previously it was accepted only at
  the last acknowledgment, which dropped resets sent with data
  outstanding and left their states for up to a day. Establishing the
  exact next sequence number remains the receiver's check (RFC 5961).
- `subr_selftest_spf.c` tests the reset window, eviction and the carry
  decision. fwdtest reloads with an IPv4 state open and then drops it
  with a policy without `keep state`. ip6test reloads with a TCP
  connection open under `default block`.

## S-PF packet path costs (2026-12-06)

This revises parts of
[S-PF connection tracking](#s-pf-connection-tracking-2026-12-02).

- A packet no longer takes `spf_lock`. Each policy slot has an array of
  per-processor entries (`struct spf_cpu`), each on its own cache
  lines, holding the packets evaluating against the slot on that
  processor and that processor's match and fallback counts. A packet
  adds itself to its processor's entry, then checks that the slot is
  still active, and backs out to retry if it is not. It drops the same
  entry when done, even after moving to another processor, so no entry
  goes below zero. A load reuses a slot only when, under `spf_lock`,
  nothing else holds it and every entry reads zero. A packet that read
  the slot as active before its retirement either shows in that count
  or sees the retirement on its second look. `SPF_STATUS` sums the
  entries.
- A slot's entries are allocated at its first load, for the processors
  running then, and never freed, so a packet racing a retirement
  touches only valid memory. Processors started later share entries.
  An allocation failure fails the load with `ENOMEM`.
- `spf_lock` is still taken by loads, and by the first IPv6 packet after
  a load to take over the pending IPv6 carry. Other IPv6 packets read a
  NULL `sp_carry6` without it.
- The transport checksum is verified only for packets that can open,
  end or reset a state: a flow's first packet, TCP segments before the
  handshake completes, and those with SYN, FIN or RST. The rest of a
  known flow's packets only refresh its timer and move its sequence
  edges within the bounds the tracker checks. TCP and UDP verify what
  they receive, so bulk traffic was being summed twice. Forwarded bulk
  traffic is no longer verified by the host at all; corruption there
  is the endpoints' to catch. The checksum never defended against a
  hostile sender, which can compute one.
- `subr_selftest_spf.c` tests which segments are verified.

## XFS V4 writer: free-space tree splits and joins (2026-12-07)

Frees no longer stop at a full or underfull free-space B+tree block.
This supersedes the in-place limit in
[the writer entry](#xfs-v4-writer-an-opt-in-gate-and-synchronous-commits-2026-12-06).
Details are in [xfs-v4.md](xfs-v4.md#stage-3-writer-free-space).

- **One AG transaction object.** `xfs_alloc.c` holds the superblock,
  AGF, AGFL and up to 24 tree blocks for one transaction, with a map of
  changed 128-byte chunks for each, and logs them as partial buffer
  items. Truncation and the standalone `xfs_free_extent()` both use it;
  allocation will add its records to the same object.
- **Refill first.** Every change starts by topping the AGFL up to one
  block per level of each tree plus two, the most that a split at every
  level of both trees can take, so a split never finds the list empty
  halfway. The blocks come from the end of the longest free extent; an
  AG with too little free space feeds the list from the extent being
  freed.
- **Classic B+tree balancing.** Full blocks split in half; a block
  other than the root below half full borrows one entry from a sibling
  under the same parent, else joins its right-hand block into the left
  one; a root node with one child goes away. Non-root blocks therefore
  always hold at least the minimum that `xfs_repair` checks, which the
  in-place edits could not promise.
- **Recovery keeps its own code.** The orphan reclaim in `xfs_replay.c`
  builds whole tree images for its frees and stays as it is. Moving it
  onto `xfs_alloc.c` is left until allocation settles the interface.

## XFS V4 writer: block allocation (2026-12-07)

`xfs_alloc_alloc()` takes an extent of between a minimum and a maximum
length from one AG, in the same transaction object as frees. Details are
in [xfs-v4.md](xfs-v4.md#stage-3-writer-free-space).

- **Policy.** The hint first, so a file grows contiguously; then the
  shortest extent at least the maximum length, which leaves long extents
  whole for later; then the longest extent that reaches the minimum.
  A search of the by-block tree for space near a target block is left
  out: it serves placement goals (data near its inode, files near their
  directory) that no caller has yet.
- **No reservation yet.** The AGFL is refilled before anything is taken,
  but there is no per-mount reserve of blocks for metadata, so an
  allocation can take the last free blocks. A later free then refills
  the AGFL from the blocks it frees. A reserve comes with delayed
  allocation or with callers that need room for their own metadata.
- **Owners log themselves.** `xfs_alloc_extent()` allocates in a
  transaction of its own, for tests. Callers that keep the blocks will
  log their mapping in the same transaction, so a crash never leaves
  blocks taken from free space with nothing pointing at them.

## XFS V4 writer: synchronous writes (2026-12-07)

Regular files take data on a writer mount. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-writes).

- **Write-through, data first.** Each `VOP_WRITE` writes its data to the
  blocks and flushes before the transaction that maps new blocks or
  raises the size, so a crash never exposes blocks of stale contents or
  a size past the data. There is no delayed allocation and no dirty
  page writeback yet; both come with the batching that replaces
  synchronous commits.
- **Trim before growing.** Blocks mapped past the end of file are freed
  before a write grows it, rather than written over, so preallocated or
  unwritten blocks past the end never become part of the file with
  stale contents. Unwritten extents inside the file are converted as
  they are written, in transactions of the inode alone (added the same
  day).
- **Small runs.** At most 16 blocks are allocated per transaction, which
  keeps each one's journal record and free-space changes within the
  transaction limits whatever the tree shapes.
- **No-vnode writes.** `xfs_write_inode()` also takes an inode without a
  vnode, writing through a scratch page, which the self-tests use.

## XFS V4 writer: file creation (2026-12-07)

`VOP_CREATE` makes regular files on a writer mount. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-file-creation).

- **One transaction.** The directory's new local data, the new inode's
  core, the AGI, the inode B+tree leaf and the superblock's free inode
  count are logged together, so a crash leaves either no trace of the
  name or a complete empty file under it. No intent items are needed.
- **Existing chunks first.** The inode is the lowest free one in the
  leftmost B+tree record with any free, in the directory's group first.
  Allocating a new chunk of 64 inodes, a short-form directory that
  outgrows the inode and the larger directory forms come later and fail
  with `EOPNOTSUPP` for now.
- **Directory rwlock.** Directories take the inode rwlock too: shared
  for lookups and `readdir`, for update by a create, before the journal
  mutex, so a reader never sees the local data part way through a
  change.
- **Padded local data.** A local data fork is logged at its exact length
  in the inode format, in a region padded to four bytes, as replay
  already read it.

## XFS V4 writer: removal and inode free (2026-12-07)

`VOP_REMOVE` removes regular files on a writer mount, and the last
release of a file with no links frees it. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-removal).

- **Orphan first.** The last link goes in the transaction that puts the
  inode on its AGI unlinked bucket, and the free comes later, at
  `VOP_INACTIVE`. Open files stay readable after removal, and a crash in
  between leaves an orphan for journal recovery's existing reclaim
  rather than lost blocks or a free inode that a name still reaches.
- **Inode buffer items for list pointers.** Next-unlinked pointers lie
  outside the logged core, so they go in inode buffer items with the
  inode-unlink flag over the inode's cluster, as replay already took
  them from stock checkpoints.
- **Chunks stay.** Freeing the last inode of a chunk leaves the chunk
  allocated. Releasing chunks, as recovery already can, comes with chunk
  allocation.

## XFS V4 writer: block-form directories and mkdir (2026-12-07)

Directories grow past the inode, and `VOP_MKDIR` makes them. Details
are in [xfs-v4.md](xfs-v4.md#stage-3-writer-directories).

- **Conversion on its own.** A short-form directory that outgrows the
  inode becomes a block-form directory in a transaction of its own
  before the entry is added. Each transaction stays small, and a crash
  between them leaves a valid directory without the name.
- **Offsets kept.** Short-form offsets are the block-form offsets the
  entries get, and block edits never move an entry. Readdir positions
  stay valid across conversion and edits.
- **Pure block edits.** `xfs_dirw.c` changes a block's bytes and
  nothing else, so a self-test can check them against a model without
  a volume. The writer logs only the 128-byte chunks that changed.
- **Leaf form later.** A full block becomes a leaf directory; see "Leaf
  directories" below. A full leaf fails with `EOPNOTSUPP` until the node
  form is written.

## XFS V4 writer: rmdir, links and rename (2026-12-07)

`VOP_RMDIR`, `VOP_LINK` and `VOP_RENAME` work on a writer mount, and
the last release of a removed directory frees it. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-rmdir-links-and-rename).

- **Two editors.** Every namespace operation is built from a directory
  editor and an inode editor and commits whatever they changed as one
  transaction. Create and remove were rewritten on them, so short and
  block form, conversion and the unlinked list are handled in one place.
- **A rename mutex.** One mutex per mount serializes renames, so the
  walk up ".." that refuses a directory moving below itself sees a tree
  that no other rename changes. Directory rwlocks are then taken in
  inode number order, so operations that hold several never deadlock.
- **Cancel the freed block.** A removed block-form directory frees its
  block in a transaction that also logs a cancel item for it, so replay
  never writes the block's earlier logged chunks over its next use.
- **Phases and dirty blocks in the test.** The crash sweep of 33
  operations runs in phases and restores only the blocks each run
  wrote, which keeps it to a few seconds of the self-tests' time limit.

## XFS V4 writer: leaf directories (2026-12-07)

A full block-form directory becomes a leaf directory with one leaf
block, and grows by data blocks. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-leaf-directories).

- **Shape changes on their own.** Conversion to leaf form and each new
  data block are transactions of their own before the name's, as the
  conversion to block form is. A crash between leaves the shapes Linux
  also leaves, and the name's transaction never allocates, so it never
  needs a second group's free space beside an unlinked-list change.
- **Empty data blocks stay.** Removal never frees a data block. Linux
  does the same when it cannot, so the shape is valid, and freeing
  waits for the directory's own removal, which frees every block in one
  transaction so recovery never finds a leaf directory without its leaf.
- **Lookups by magic.** The reader chose block form by size alone, which
  a leaf directory with one data block breaks; it now checks the first
  block's magic.
- **A sampled crash sweep.** The leaf part of the namespace self-test
  sweeps crashes through the operations that change a directory's form
  and a sample of the rest, which keeps the self-tests in their time
  limit.

## XFS V4 writer: B+tree data forks (2026-12-07)

Writes, truncation and file frees take a data fork that is a B+tree of
one level under a root in the inode, and an extent list that outgrows
the inode becomes one. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-btree-data-forks).

- **One array, one edit.** Each transaction reads all of the fork's
  records into a sorted array, edits it once and lays out only the
  leaves the edit reached. The map, convert and trim edits are the old
  extent-list ones on an array, so the extent-list case logs exactly
  what it did before, and the tree code never interprets an edit.
- **Even leaves, half full.** The leaves in reach of an edit share its
  records evenly in as few leaves as hold them, widening by a neighbour
  when they hold fewer than half a leaf. That keeps every leaf but an
  only one at least half full, as stock trees are, and covers split,
  borrow and join with one rule.
- **One level for now.** The nine root slots of a 256-byte inode run
  out somewhere between 1,144 and 2,287 records, depending on how full
  the leaves are. A deeper tree, or a change that would need a second
  group's free space, fails with `EOPNOTSUPP` before anything changes.

## Shared writable file mappings and XFS writeback (2026-12-07)

A `MAP_SHARED` mapping of a regular file may now be writable when the
descriptor is open for writing and the file system sets `VFS_MAPWRITE`,
which only an XFS writer mount does so far. This lifts, for XFS, the
item that [Swap and paging](#swap-and-paging-2026-11-29) left for
later. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-shared-mappings).

- **Dirty on the first write fault.** segvn maps a shared file page
  read-only until a write fault, which marks the page dirty
  (`page_setdirty()`) and only then makes the translation writable. The
  page joins the vnode's dirty list, so bdflush, sync and unmount write
  it back through `VOP_PUTPAGE` as they already do for ext2 and dosfs.
  No page-table dirty bits are read.
- **Unload before writing.** Writeback removes every translation of a
  page (`pvn_unmap()`, which drops the hold each translation has on the
  page) before copying it, so a store after the copy faults and dirties
  the page again rather than being lost. A page that
  a soft-locked address space still maps is written and left dirty for
  the next pass.
- **Opt-in per file system.** ext2 and dosfs keep refusing writable
  shared mappings with `EACCES` until their write-back paths are checked
  against pages dirtied outside `VOP_WRITE`; tmpfs, whose pages are the
  file, would need no write-back at all.
- **XFS writes what a write would.** A dirty page over a written block
  goes to it in place; one over a hole or an unwritten block goes
  through the transactions a write uses, and the times follow in one
  more commit. A write or truncation writes dirty pages first, since
  both may drop pages.

## XFS V4 writer: new inode chunks (2026-12-07)

The [inode tree growth decision](#xfs-v4-writer-inode-tree-growth-and-deferred-orphan-cleanup-2026-12-08)
supersedes the full-leaf limitation below.

A create that finds no free inode in any group now gives the volume a
new 64-inode chunk first. Details are in
[xfs-v4.md](xfs-v4.md#stage-3-writer-new-inode-chunks).

- **A transaction of its own.** The chunk is committed before the
  create that needs it, like the directory conversions that make room
  for a name. A chunk of free inodes is a valid state on its own, so a
  crash between the two needs nothing undone, and the create's own
  transaction stays as it was.
- **Inode blocks logged whole.** The chunk's blocks are logged as full
  inode buffers rather than written before the commit and ordered
  against it. The blocks may have held metadata whose older log items
  are still in the active log; logging the new images means replay
  ends with them whatever it replays first. It costs 16 KiB of log per
  chunk for 256-byte inodes, and larger inodes need a larger log
  record than the tests have (`EOPNOTSUPP` for now).
- **Stock placement rules, simple search.** Alignment comes from
  `inoalignmt`, the share from `imax_pct`, and inode numbers stay
  below 2^32 as an `inode32` mount would keep them. The search is near
  the directory, then near each group's newest chunk, then the
  shortest free extent that holds an aligned run; it does not try to
  keep a chunk next to its neighbours.
- **No inode B+tree split yet.** A full leaf holds 255 chunks (16,320
  inodes) in a group, which the fixtures and test images do not reach.
  Splitting it, and freeing chunks that become wholly free, come later.

## MSI-X entries masked before use (2026-12-07)

This revises
[MSI and MSI-X interrupt affinity](#msi-and-msi-x-interrupt-affinity-2026-11-26).

- When a function's MSI-X table is first mapped, every entry is masked
  before MSI-X is enabled. Only the entries a driver programs are
  unmasked. Previously the other entries kept whatever reset or the
  firmware left in them.
- An entry nobody programs has message address 0. A device can still
  signal on it: an NVMe controller always signals its admin queue on
  vector 0, which Belka's driver polls and does not program. On the
  NUC6i5SY, VT-d reported a Crucial P310 writing to page 0 during its
  attach. An unmasked entry 0 is the likely cause, not yet confirmed
  on that machine. A masked entry only sets its pending bit.

## XFS V4 writer with symbolic links and node directories (2026-12-07)

The writer creates inline and remote symbolic links. A remote target is
flushed before the transaction publishes the inode and name. Last unlink
keeps the target intact until the checkpoint that frees the inode and
target together. See [symbolic links](xfs-v4.md#stage-3-writer-for-symbolic-links).

A full directory leaf moves its free-space index to a separate block.
Leaf splits commit their mappings, sibling pointers and parent hash
bounds together, before a namespace operation uses the new space. The
writer handles 4 KiB directory blocks, one free-index block and a
level-one directory index. Directory mappings may use inode extents or
the writer's supported B+tree fork. See
[node directories](xfs-v4.md#stage-3-writer-for-node-directories).


## XFS V4 writer inode tree growth and deferred orphan cleanup (2026-12-08)

New inode chunks can split a full inode tree and raise the root. New
tree blocks come from the same group's free space. The chunk and tree
changes share a checkpoint, subject to the volume's journal record size.
This updates the earlier
[inode chunk decision](#xfs-v4-writer-new-inode-chunks-2026-12-07).

A failed last-reference cleanup leaves a replayable unmount. A clean
record would hide the orphan chain from ordinary mount-time recovery.
This applies to the supported B+tree data forks, whose last link can
now be removed, as well as to the other inode types the writer removes.


## Ordinary XFS V4 writes (2026-12-08)

The Stage 3 writer opens on ordinary read-write mounts in the
[tested V4 profile](xfs-v4.md#stage-3-ordinary-write-profile). The
`writer` mount flag keeps its number and permits experimental writes
outside that profile. Creation refuses a parent directory with a default
ACL until the kernel can inherit it.


## Belka native volume and journal identity (2026-12-08)

The first V4-derived native revision uses `BLKX` in all superblocks
and `BLT1` in the V2 journal format word. Packed timestamps use the
existing V2 inode's timestamp slots. Belka initially accepts the native
format on clean read-only mounts. The stock codecs remain available
under their existing identifiers. See the
[native read path](xfs-v4.md#stage-4-native-read-path) and the subsequent
[native writer decision](#belka-native-writer-and-recovery-2026-12-08).


## Belka native writer and recovery (2026-12-08)

The Stage 3 writer can modify native volumes within its supported
profile. The native journal uses a little-endian 64-bit value for each
packed inode timestamp, matching the width of the big-endian inode
field. Live commits, recovery commits and clean markers share the
volume's format identity. See
[native writes and recovery](xfs-v4.md#stage-4-native-writes-and-recovery).


## Belka native image tools (2026-12-08)

The initial formatter creates offline regular-file images with four
allocation groups and eager counters. It uses the shared native
journal encoder and publishes a complete image under a new pathname.
The journal inspector's explicit native mode verifies the offline
allocation metadata and reports when kernel recovery is needed. See
[native image tools](xfs-v4.md#stage-4-native-image-tools).

The checker uses the same extent and B+tree decoder as the host orphan
reclaim path. It checks block ownership across allocation metadata and
both inode forks, then tests namespace connectivity and lookup index
coverage on the clean image.


## Stock and native XFS migration (2026-12-08)

The Stage 4 migration path copies files into a freshly formatted
volume using Belka's `pax -rw -pe`. Both copy directions are covered
on 512-byte and 4 KiB sectors. Stock V4 rejects a 2040 timestamp
with `EOVERFLOW`, leaving the target inode's timestamps intact.
The tool's timestamp precision and metadata coverage are documented
under [Stage 4 migration](xfs-v4.md#stage-4-migration-by-copying-files).


## Native XFS root images (2026-12-08)

Normal root and live images default to native XFS. The build populates
a new image with Belka's writer in a bootstrap guest, then runs the
offline checker before publishing the image. The bootstrap uses a
read-only ext2 staging image. Select `ROOT_FS=ext2fs` for the legacy
build and its original image paths.

The kernel identifies an XFS root by its superblock magic and replays
a dirty journal before a read-write mount. A `rootro` XFS boot requires
a clean journal. Shutdown flushes mapped pages and appends an XFS
clean record only after checking that no orphan chain remains.


## S-PF extended rules and state settings (2026-12-08)

The version 2 S-PF ioctls carry up to 1,024 logical rules and a pool
of bounded address or port selectors. Lists and ranges stay in one
rule, with one counter, and negation applies to the whole selector.
Existing version 1 load and status request layouts retain their ABI.
Version 1 status returns `EOVERFLOW` for a policy with more than 128
rules.

Each IP hook supplies its own interface name. IPv4 uses its attach
name and IPv6 can name the link before attach with `IP6_IFNAME`.
State carry rechecks those names at the original hooks. The default
table is 4,096 states per family. The loader can resize the reserved
slot and turn half-open eviction on or off. The set lookup stays
four ways. Reloads retain the hash key and carry established TCP and
UDP before half-open TCP.

Decisive rules with `log` send a kernel notice through STREAMS to
syslog. An atomic budget limits logging across both families and
policy reloads. See the [S-PF guide](../stateful-packet-filter.md).

## Belka 0.2-CURRENT (2026-12-08)

Belka's boot banner now shows `Belka 0.2-CURRENT`. The shared kernel
version definitions keep the banner and the System V `uname` fields
in sync. The release is `0.2` and the version is `CURRENT`.
This supersedes [Belka 0.1-CURRENT](#belka-01-current-2026-11-29).

## XFS orders file data with the checkpoint body (2026-12-12)

Live file writes can pass their data dependency to the journal. For a
multi-sector checkpoint the body flush orders the file data as well.
A single-sector checkpoint still flushes pending data before writing
its header. Home metadata is flushed before a subsequent commit can
retire the current record. The record format and recovery publication
sequence are unchanged. The simulated power-loss checks verify both
sector sizes around the header write.
[Ordered data and the journal body](xfs-v4.md#ordered-data-and-the-journal-body)

## XFS coalesces data writes and allocates larger runs (2026-12-12)

A write stages up to 64 KiB of consecutive pages per device submission.
The staged buffer preserves the page cache and existing partial-block
copy semantics. A single-block write goes directly from its page.
Allocating or converting an extent now covers up to 1 MiB of one
write, capped at the next mapping. It retains the data and journal
ordering decided above. A 17-block crash-sweep fixture verifies two
data submissions and a single allocation transaction on both sector
sizes. [Stage 3 file writes](xfs-v4.md#stage-3-writer-writes)

## XFS caches directory blocks in the metadata buffer cache (2026-12-12)

Mapped directory lookups and readdir use the same device and physical
block keys as other XFS metadata reads. The reader copies each buffer
into its existing parsing workspace and releases it. Live home writes
invalidate any old copy before submitting the direct write under the
directory update lock. The same invalidation covers blocks reused for
regular file data. Unmount and exclusive journal replay purge the
device buffers. Directory validation and log ordering are unchanged.

## XFS clusters demanded file page-ins (2026-12-12)

A regular read can fill consecutive cold pages with one request of up
to 64 KiB, capped by the device, the written extent, the read range
and EOF. The first page follows the usual blocking page-cache lookup.
A nonwaiting insertion reserves each additional uncached page and
stops at the first cache hit or allocation failure. The read path
publishes completed pages after copying the fetched bytes and zeroing
a partial EOF page. Sparse and unwritten pages stay zero-filled.
An unsuccessful cluster discards the additional pages and retries
the demanded page alone, so a later bad block cannot hide a readable
prefix. Mapping faults remain single-page reads.

## XFS adapts read-ahead to consecutive file reads (2026-12-12)

The inode keeps an atomic hint for the next file page and the streak
of consecutive page-sized or larger completed reads. Two consecutive
transitions enable a two-page window, which doubles up to 64 KiB
while the reads continue. A discontinuity resets the streak. A
competing reader can replace the hint without blocking an I/O
operation. The predictor is shared by the inode's open handles.

Read-ahead extends the existing demand cluster on a cache miss.
The cluster stays within a written extent, EOF and the device
request limit. Page faults remain demand-only. A failed speculative
cluster uses the same demand-only fallback as a failed demand
cluster. The regression fixture covers the ramp, a seek, and an
I/O error on a speculative page on both sector sizes.

## XFS uses larger virtio-blk read requests (2026-12-12)

The block layer can advertise a read limit separately from the
default transfer size. GPT partitions inherit it from the disk.
Virtio-blk allows reads up to 256 KiB when its negotiated data-segment
limit and virtqueue have room. The calculation reserves descriptors
for the request header, status byte and possibly unaligned buffer.
A smaller segment-size limit reduces the request size. A queue with
room for one data segment uses an aligned bounce page when needed.
Writes retain their 64 KiB ceiling, subject to device limits.
[Virtio block configuration](https://docs.oasis-open.org/virtio/virtio/v1.2/cs01/virtio-v1.2-cs01.html)

XFS demand clustering and the adaptive window can use the larger
read limit. Devices without an override retain the prior cluster
ceiling. A cluster still stops at an extent boundary, EOF or an
existing cached page. This extends the limit in
[XFS adapts read-ahead to consecutive file reads](#xfs-adapts-read-ahead-to-consecutive-file-reads-2026-12-12).

The five-run QEMU/KVM comparison includes both Belka request limits
and Linux XFS V5. Sequential reads used fewer device requests and the
initial random-read timing difference did not recur in an alternating
before-and-after run. [Read throughput and request counts](../images/xfs-virtio-read-profile.svg)

## Opt-in network profiling (2026-12-12)

`make NET_PROFILE=yes` builds an instrumented kernel under a separate
`build/*-netprof/` directory. Add `netprofile` to the Limine kernel
command line to collect counters. Boot the same kernel without that
option for the instrumentation-off control. Use an isolated guest or
test machine. At halt, the kernel writes cumulative `netprofile count`
and `netprofile time` records to the console. Run one workload per boot
when attributing the counters to a specific workload.

The counters cover virtio-net submissions, queue interrupts and
completions, RX worker batches, selected DLPI and TCP allocation and
copy sites, and TCP ACKs, retransmits, and send-window stalls. Window
wait totals cover completed stalls, classified by the first limiting
window, through the next attempt to send new data. The syncq counters
cover data and protocol messages across STREAMS. Each timing record
contains the number of eligible events, completed samples and total
sampled nanoseconds. Timings sample every 64th event, include any
preemption, and can nest where one put procedure drains another syncq.
Treat the samples as elapsed-time measurements and use host or guest
CPU accounting for CPU use.

The counters use atomics. Samples use the existing monotonic clock and
add no lock acquisitions to the packet path. The kernel compile option
keeps the extra message and TCP connection fields out of default builds.

## Virtio-net batches RX refills (2026-12-12)

The receive worker reposts buffers in groups of up to eight and
immediately posts the remainder of the completion list. A sparse
arrival still gets its buffer back when the worker handles it.
Each successful group publishes the available index once and sends
one notification. Descriptor preparation and cookie ownership use the
same rules as single submissions. If batch preparation fails, the
virtqueue publishes the prepared prefix and leaves the rest with the
caller. The receive worker uses space reclaimed by completion and
retains its existing fatal handling of an unexpected refill failure.

The RX batch uses the existing virtqueue lock and the producer barrier
before updating the available index, followed by the full barrier before
the device notification. The worker enters the batch without holding
the receive-completion lock and does not wait for descriptors. After
initial queue population, each `rx_refill` timing event covers one
batch submission.

## Virtio-net reuses transmit buffers (2026-12-12)

Each interface caches completed transmit buffers up to its TX queue
size. The cache starts empty and grows on demand through the existing
nonblocking allocation path. Buffers have space for a full Ethernet
frame and a virtio header, which is initialized on allocation. The TX
descriptor covers the current frame length. Completion returns the
buffer after DMA unload, and submission failure returns it directly.
The device reset and queue teardown release DMA-owned buffers at
detach. Detach then frees the cached buffers, with transmit streams
closed and the interrupt handler drained.

## Virtio-net batches TX notifications (2026-12-12)

The TX queue publishes each frame as it arrives. It kicks immediately
when no work from the previous kick is outstanding, or after eight
new entries. Otherwise the completion path kicks when the used index
reaches the previous kick's available index and pending entries
still need service. If the device has already consumed the pending
entries, the completion path clears the pending count. This bounds
the batch by count and device progress without waiting for a future
sender or a timer. The available-index update precedes the used-index
check across a full barrier. Submission and completion share the
virtqueue lock and compare indices across 16-bit wrap. Detach closes
the transmit entry point and clears pending notifications under the
queue lock before device reset.
[Virtio 1.2 split virtqueue specification](https://docs.oasis-open.org/virtio/virtio/v1.2/cs01/virtio-v1.2-cs01.html)

## Virtio-net constructs DLPI frames in the transmit buffer (2026-12-12)

DLPI validates the destination and payload and constructs a small
Ethernet header. Virtio-net borrows that header and the STREAMS data
chain for the duration of its nonblocking output callback. It copies
the frame directly into a reusable TX DMA buffer and zeroes any
minimum-frame padding before publication. DLPI frees the message
after the callback returns, and the virtqueue owns only the TX buffer.
Drivers with a contiguous output callback use the same frame-copy
routine with a temporary buffer.

## IPv4 TCP shares single-block transmit payloads (2026-12-13)

The bulk upload profile after the DLPI copy removal showed one TCP
send-queue copy per payload byte, no peer-window stall, and no
retransmissions. A segment wholly within one IPv4 send-queue block
now takes a reference to its data block and sets independent message
cursors to the segment range. TCP builds a private header, and IPv4
checksums the chain and updates the header. The ACK path can trim or
release the send-queue block while the segment holds its own reference.
The allocation-and-copy path handles spans across blocks, duplication
allocation failure, and IPv6 output, which currently pulls up the
entire datagram.

## The I219 receiving nothing again (2026-12-13)

**Context:** On the NUC6i5SY the I219-V links at 1000 Mb/s, its PHY
reports both receivers good, and frames go out, but the MAC counts no
frame received (TPR 0, nothing missed), as before
[The I219's K1 at 1000 Mb/s](#the-i219s-k1-at-1000-mbs-2026-11-29).
Since the boots that leased an address, VT-d has taken the I219 into
a domain of its own, and receive control has dropped multicast
promiscuous mode for the hash filter.

**Decision:** two switches for one boot to tell these apart:
- `iommu=off` (already there) leaves VT-d off.
- `e1000g_promisc` keeps the unicast and multicast promiscuous bits on
  in receive control, whatever the streams ask, ruling out the address
  filters.

With `e1000g_report`, the PCH's report now also gives FEXTNVM6 and the
Kumeran K1_CONFIG register, to show whether the PLL request and K1
setting `pch_k1` makes are still in place.
- **Result (the same day):** `iommu=off` made no difference.
  `e1000g_promisc` leased an address on its boot, and two boots
  without it failed, as every boot had since the hash filter. The
  Nov 29 driver that leased on four boots kept multicast promiscuous
  mode on, and so did the boot that worked. With FEXTNVM6's PLL
  request set and K1 configured as `pch_k1` leaves them, the K1 fix
  still held while it failed.
- **Decision:** the PCH parts keep multicast promiscuous mode on, as
  before the hash filter. Why the I219's filters pass nothing without
  it, DHCP offers included, is not known. The report now also counts
  broadcast and multicast frames received, so the next boot shows
  which kind of frame the mode lets through.
- **Result of that (the same day):** no lease with multicast
  promiscuous mode alone, and no frame of any kind counted. Only
  unicast promiscuous mode lets frames through, and the network is
  quiet enough that the promiscuous boot saw only the five DHCP and
  ARP frames for this host. So what fails is the match on the
  station's own address. The PCH no longer keeps multicast promiscuous
  mode on.
- **Decision:** attach writes RAL0 and RAH0 back whole, with the
  address, the valid bit, and every other field of RAH0 zero.
  Previously it only set the valid bit, and only when it was clear,
  keeping whatever the reset left in RAH0's address select and pool
  fields. With `e1000g_report`, attach prints RAL0 and RAH0 as loaded,
  and the report prints them as they are, to show whether that was it.
- **Result of that (the same day):** RAH0 came out of reset as
  `0x8000f22e` and RAL0 as `0xebedaeb8`: the right address, valid, no
  other field set. That was not it, and still nothing came in. The
  receive control register was the same as the Nov 29 driver's, which
  leased. Nothing else turns on unicast promiscuous mode, then or now.
  So with the same filter settings, frames that passed then do not now.
- **Next:** with `e1000g_report`, the first twelve frames each way
  are printed with their destination, source and type. On a boot with
  `e1000g_promisc` that shows where the frames that do arrive are
  addressed. If it is this station, the I219's own-address match is
  failing; if it is another address, something sends this host's
  frames there.
- **Result of that (the same day):** with `e1000g_promisc`, the next
  boot also received nothing: no frame counted, in promiscuous mode.
  So the earlier promiscuous boot that leased was luck, not the
  filters. The trace showed the DHCP discovers leaving with the right
  source. Frames are not reaching the MAC from the PHY at all, on most
  boots, as on Nov 29: about one boot in eight has worked since.
- **Decision:** the driver now does what the host driver must on these
  chipsets when no management firmware runs. The PHY's own SMBus mode
  is unforced (page 769, register 23, bit 0). Its ultra-low power
  settings are cleared and applied (page 779, register 16, then its
  start bit). FEXTNVM7's disable-SMBus-on-PERST bit is cleared, and K1
  is enabled in the PHY (page 770, register 17, bit 14; `pch_k1` still
  turns it off in the MAC at 1000 Mb/s). Those pages are at PHY address
  1, selected by writing page << 5 to its register 31. Belka never
  touched any of them before: firmware or a previous system that leaves
  the PHY forced to SMBus gets a PHY that answers MDIO and keeps its
  link but passes no frames to the MAC. Clearing only the MAC's SMBus
  bit, as before, does not bring it back. The register numbers and the
  order come from FreeBSD's BSD-licensed Intel e1000 code (the ULP exit
  without firmware). With `e1000g_report`, the two PHY registers are
  printed as found and in each report.
- **Result of that (the same day):** the PHY was not forced to SMBus
  (CV_SMB_CTRL `0x8000`), and ULP_CONFIG1 held only `0x800`, which the
  driver cleared. Still nothing received. SMBus mode was not it.
- **Decision:** the driver now also makes the PHY settings that the
  same reference makes after a PHY reset, on resume, and at link up,
  none of which Belka made before:
  - after reset, host wake-up off (page 769, register 17, bit 4);
  - with no management firmware, as on resume from sleep: automatic
    LPI off (772.18 bit 11), SMBus release kept disabled (772.26 bit 4),
    multicast table reset off (772.29 bit 1), and the proxy control
    cleared (page 800, register 70, reached through the wake-up access
    enable in 769.17 bit 2 and the address and data registers 0x11 and
    0x12). A system that shut down with wake-on-LAN sets these the
    other way;
  - at each link up, the PLL clock gate delay (772.28: 0xfa at 1000
    Mb/s, 0x3e8 below) and, on the 100 series, the receive buffer's
    pointer gap (776.20: at least 0x18 at 1000 Mb/s, 0xc023 below).

  With `e1000g_report`, the wake-up registers are printed as found, and
  each report prints the host wake-up, pointer gap and clock gate
  registers.
- **Result of that (the same day):** the NUC leased an address on
  every boot. PORT_GEN_CFG came out of reset as `0x383c`, with host
  wake-up (bit 4) set, and reads `0x382c` once cleared. The other
  wake-up registers were already as the driver leaves them (LPI_GPIO
  `0x40c9`, MEMPWR `0x2fff`, CGFREG `0xff00`). So the cause was most
  likely the PHY left in host wake-up by whatever ran before. In that
  mode the PHY keeps its link and its receivers good but hands frames
  to its own wake-up logic, not the MAC. That also explains why the
  fault came and went between boots. The link-up clock gate and pointer
  gap changed in the same commit, so they cannot be ruled out entirely,
  but nothing pointed at them.
- **Closed:** the fix stays as committed. The two one-off attach
  prints are gone (RAL0 and RAH0 as loaded, the SMBus and ULP
  registers as found), since neither was it. `e1000g_report` keeps the
  frame trace, the wake-up registers as found and the PHY lines, and
  `e1000g_promisc` stays, for the next network card that misbehaves.

## IP sums contiguous checksum ranges a word at a time (2026-12-13)

After TCP payload sharing, bulk upload spent little time blocked by
the send windows and the IPv4 output timer still covered the software
transport checksum on every segment. The checksum routine now adds
native 64-bit words with end-around carry, folds them to 16 bits and
converts the byte order. Residual bytes and odd STREAMS block
boundaries retain their checksum positions. The same routine serves
the IPv4 and IPv6 software checksum callers. The STREAMS self-test
compares split and unaligned chains with an independent byte sum.

## skld: the Skylake driver's skeleton and state dump (2026-12-13)

**Context:** stage 2 of the Skylake plan. Stage 1 starts the
display-only VT-d unit when the GPU is claimed. The next stages program
the display, so first the driver has to show what the firmware left:
which power wells, clocks, ports, transcoders and planes are on.

**Decision:** `usr/sbin/skld`, on libgfx, in the shape of rv100d:
- **The program** (`skld.c`): the GPU found by the device IDs in
  Volume 4's table, or named, and claimed. BAR 0 (16 MB: registers in
  the first 2 MB, the global GTT in the last 8) is mapped uncached, and
  the watchdog is set. It prints the device, revision, BAR sizes and
  the transcoders that run. Memory decoding, which the firmware leaves
  on for its framebuffer, is all reading needs. Only if it is off is
  the claim enabled, which needs the IOMMU.
- **The dump** (`skl_dump.c`, `-d`): the power wells with who asked for
  each (firmware's PWR_WELL_CTL1, the driver's CTL2) and the fuse and
  DC state registers. Then the CD clock and DPLL 0's VCO, and DPLLs 0
  to 3: enabled, locked, and DP link rate or HDMI configuration. Then
  the port straps, each DDI's buffer, lanes and the DPLL that clocks
  it. Then transcoders A, B, C and EDP: running, port, HDMI, DVI or DP
  mode, bits per colour and timings. Last, each pipe's source size,
  frame counter and cursor, and its enabled planes' size, position,
  format, tiling, stride in bytes, surface and offset. `-r` also prints
  every register read. It only reads; a register in a power well that
  is off reads zero.
- Register offsets and fields are from Intel's public Skylake PRMs:
  Volume 2c (Registers, parts 1 and 2), Volume 4 (Configurations) and
  Volume 12 (Display), now at cdrdv2-public.intel.com. A field the PRM
  text did not confirm is printed raw, not named (the cursor control,
  the pixel formats it does not list).
- The dump reads through a callback, so `-T` checks it against a
  made-up register file: an HDMI 1920x1080 transcoder B on DDI B,
  clocked by DPLL 1, with an X-tiled plane on pipe B.

**Testing:** utiltest runs `skld -T` (no failures), and `skld`, which
must find no Skylake GPU under QEMU. The dump of a real GPU can only be
checked on the NUC. Once the GPU is claimed the kernel console stops
drawing on the firmware's framebuffer, and ending the claim resets the
GPU, so there it is run over SSH.

## TCP and IPv4 limit STREAMS pullup checks to the header (2026-12-14)

The checksum profile recorded about 196,600 IPv4 output packets in
four uploads. Each TCP packet reached IPv4 with a private contiguous
header block and could trigger three fixed-length pullup checks.
Fixed-length checks now stop when the same-type prefix covers the
requested bytes. They still copy an unaligned or shared first block.
IPv4 and TCP input skip a second pullup when their validated header
length equals the minimum already checked. IPv4 output applies the
same rule to its IP header. Headers with options and full-message
pullups keep their existing behavior.

## Virtio-net maps eligible IPv4 TCP payload blocks directly (2026-12-14)

The post-pullup TCP upload profile counted about 279 MB copied into
virtio-net transmit buffers across four transfers. For eligible IPv4
TCP packets, the Ethernet output callback takes ownership of the data
chain. Virtio-net assembles the headers in its reusable transmit buffer
and maps the internal STREAMS payload block separately. The payload
must have at least 512 bytes, and the headers and payload must each
fit in one page.

Two ordinary ring descriptors per frame produced ring-full drops in
a four-flow upload. With `VIRTIO_F_INDIRECT_DESC`, virtio-net reserves
one page of two-entry tables, one table per TX ring slot. Each split
packet therefore takes one slot. The table page stays mapped for the
queue's lifetime. The queue unloads each packet's data mappings before
the completion or teardown callback frees its chain. Devices without
the feature and packets that cannot use an indirect table use the
contiguous transmit buffer. The caller releases those chains after
submission, keeping external buffer callbacks outside the queue lock.
[Virtio 1.2, §2.7.5.3](https://docs.oasis-open.org/virtio/virtio/v1.2/cs01/virtio-v1.2-cs01.html)

## skld shows its own buffers on the firmware's mode (2026-12-14)

Stage 3 of the Skylake driver. `skld -s` takes over plane 1 of a pipe
the firmware left running and keeps its mode; modesetting is Stage 5.
`skld -t` tests the same parts against the GPU. The facts come from
Intel's public Skylake PRMs: Volume 2c for the plane, cursor and live
surface registers, Volume 5 (Memory Views) for the global GTT, and
Volume 12 for the HDMI DPLL formula.

- **The pipe:** the first with plane 1 on whose frame counter moves.
  That needs no knowledge of which transcoder feeds which pipe, which
  the eDP transcoder chooses through a field the extracted Volume 2c
  text does not describe.
- **Memory:** one scattered DMA allocation holds three framebuffers
  (two to flip between, one for the console), a 64x64 ARGB cursor and a
  scratch page. The GTT maps them at the top of the graphics memory
  aperture, so the CPU draws through BAR 2 (write-combining), as the
  kernel console does. The display engine does not snoop the CPU's
  caches, and DMA memory is mapped cacheable, so drawing through the
  aperture also avoids flushing caches. Reading the DMA memory, as the
  tests do, flushes the lines first.
- **The GTT range:** each buffer has a 1 MB slot, which also meets the
  PRM's 256 KB surface alignment. The 136 entries the PRM requires past
  a surface, and the cursor's 2, point at the scratch page. Every entry
  in the range is skld's, so no display read can reach memory outside
  the claim and fault in the IOMMU; 8 faults revoke the claim. The
  entries found there are saved and put back.
- **The GTT entries** are 64-bit: bits 38:12 the page, bit 0 present.
  They are written through BAR 0 from 8 MB, high half first, so an entry
  is never present with half an address. The GPU snoops those writes
  to invalidate its TLBs.
- **Flips and the cursor:** the plane's registers are written, then
  armed by PLANE_SURF; the cursor's are armed by CUR_BASE. Flips are
  polled through PLANE_SURFLIVE and the frame counter, with no
  interrupt. The plane is set to linear X:R:G:B with alpha and rotation
  off; its buffer allocation and watermarks stay the firmware's, which
  is safe while the size and format match a linear 32-bit plane.
- **The console** is lent the third buffer through BAR 2. Its eight
  panic writes set the plane as skld does, turn the cursor off, and
  write the surface last, which arms the rest.
- **Restoring:** the found plane and cursor registers are written back,
  the found surface last. Once it is live and two more frames have
  passed, the GTT entries are put back.
- **The dump** now decodes an HDMI DPLL: the DCO is 24 MHz times
  CFGCR1's integer and fraction, and the symbol clock is the DCO over
  P, Q and K, over 5. The NUC's DPLL 1 decodes to 108 MHz, VESA
  1280x1024 at 60 Hz. A pipe whose source size reads 0 is "not set".

**Testing:** `skld -T` now also runs the GTT layout, entries, take,
flip, cursor, console writes and restore against a writable fake
register file. In the fake, each read of a frame counter is a new frame
and the live registers show what was last armed. QEMU has no Skylake
GPU, so `skld -t` and `skld -s` can only run on the NUC.

## A claim may end with its device left running (2026-12-14)

On the NUC, `skld -t` passed, but a following `skld -s` found no pipe
running. The end of the `-t` claim had reset the GPU, and the reset
turned the display off. Every claim end stops the device, so that a
claimant cannot leave DMA running after it is gone. A display driver
that has put the display back as the firmware set it would rather the
picture stayed, with the console drawing on it again.

`PCIIOC_KEEP` (libgfx's `gfx_keep`) asks for that at the close. It
needs the device's DMA remapped, else EPERM. A close after it ends the
claim in the usual order, with these differences:

- The command register's decoding and mastering bits go back to their
  values at the open, rather than off.
- The device's DMA is not blocked at the IOMMU, and it is not reset.
- The claim's DMA memory is still unloaded from the IOMMU before it is
  freed, as before. After the close the device can reach only what it
  could before the claim: for the GPU, its RMRR (the firmware's stolen
  memory, where the GTT and the boot framebuffer live). A device left
  in a bad state can fault there, but it cannot reach memory the
  kernel has given to anyone else.
- The kernel console takes back its boot display if that lies in one
  of the device's BARs. `fbcons_release` now records the length it let
  go, and `fbcons_restore` maps the same range again, clears it and
  draws on it.

A revoke, a watchdog expiry, or reaching the fault limit ends the claim
with the full stop and reset, whatever was asked. `skld` asks only when
it has put the plane, the cursor and the GTT back and checked them.
When it fails or is killed, the GPU is reset as before.

**Testing:** `fbtest` claims QEMU's standard VGA again after its first
claim, asks to keep it, and checks that the console says "the display
is back". A third claim must then take the display again. Without an
IOMMU, `PCIIOC_KEEP` must fail with EPERM.

## skld gives the cursor its own display buffer and watermark (2026-12-15)

On the NUC, `skld -s` showed its colour bars for about a second and
then a black screen. `skld -s -v` reported an underrun on pipe A every
second. `skld -t` held each buffer for a second with the cursor off and
saw none. `skld -d` showed why the cursor matters: the firmware gives
plane 1 blocks 0-445 of the display buffer and a level-0 watermark of 3
blocks, but leaves the cursor with no blocks (0-0) and every watermark
off. Volume 12 says a plane, and so the cursor, may not be enabled
without a share of the buffer and watermarks. `-s` turns the cursor on
from the start.

What `skld` does now:

- When it finds the pipe, it picks 32 blocks for the cursor, the fixed
  amount Volume 12's basic allocation suggests. It takes them just
  above plane 1's share, or else just below it, and checks them against
  every enabled plane and cursor on all three pipes. Plane 1's share is
  not changed. With no room, `skld` says so and does not take the
  display.
- The cursor gets plane 1's level-0 watermark, as the firmware
  calculated it. In Volume 12's Watermark Calculations, level 0 depends
  on the memory latency, the pixel rate and the bytes per pixel. The
  latency is the same, the cursor runs at the pipe's pixel rate as plane
  1 does, and both use 4 bytes a pixel. So `skld` does not read the
  latencies from the firmware. Levels 1 to 7 and the transition
  watermark stay off, as they are for plane 1, so the display has no
  low-power states while `skld` holds it.
- The cursor's buffer and watermarks are written while it is off, when
  they take effect at once. The values as found are put back once the
  cursor is off again, and `skld -t` checks them with the rest.

**Testing:** `skld -T` checks the placement above and below plane 1,
the refusal when neither is free, and the take's writes. `skld -t` now
also holds the cursor on for a second and checks for underruns and GTT
and IOMMU faults.

## skld reads the monitor's EDID over GMBUS and AUX (2026-12-15)

Stage 4 of the Skylake driver. Before `skld` can set a mode itself
(Stage 5), it has to know what the monitor accepts. `skld -e` reads
each port's EDID and decodes it.

**Sources:** Intel's Volume 12 (the GMBUS controller programming
interface, the GPIO pin table, and the AUX programming sequence) and
Volume 2c (GMBUS0-3, DDI_AUX_CTL, DDI_AUX_DATA, DDI_AUX_MUTEX). The
EDID layout is VESA E-EDID 1.3/1.4 and CTA-861's extension block. The
AUX message formats are DisplayPort's: native and I2C-over-AUX
requests, MOT, and the ACK/NACK/DEFER replies. No driver source was
used.

**GMBUS** (`skl_gmbus_read`): DDC on HDMI and DVI ports.
- Pin pairs 5, 4 and 6 serve DDI B, C and D, at 100 kHz.
- One indexed read with a STOP: the address, the index written, a
  RESTART and the bytes read, 4 at a time as HW_RDY says they are ready.
  A NAK or a slave-stall timeout fails the read; GMBUS is then reset
  with SW_CLR_INT and its pins let go.
- GMBUS2's INUSE is honoured as a semaphore: a read that finds it set
  leaves GMBUS alone, and it is given back after each read.
- GMBUS cannot write E-DDC's segment pointer without bit-banging the
  GPIO pins, so over GMBUS only blocks 0 and 1 are read. A monitor with
  more extensions says so in the output.

**AUX** (`skl_aux_xfer`, `skl_dpcd_read`, `skl_aux_edid_read`):
- One message of up to 20 bytes each way, the first byte in a data
  word's top bits. The timeout is 1.6 ms (Volume 12 forbids 400 µs).
- The AUX mutex is needed only with PSR or GTC in use, and `skld` uses
  neither, so it is not taken.
- The DPCD's first 16 bytes are read natively first: revision, maximum
  link rate and lane count. Then the EDID comes over I2C-over-AUX: the
  segment pointer (address 0x30) written for blocks 2 and up, the offset
  written, 16-byte reads with MOT, and an address-only read without MOT
  for the STOP, sent even after a failure.
- A DEFER from the receiver or from the I2C device is retried up to 32
  times, 500 µs apart. A NACK fails the read.
- AUX A needs power well 1 and no DC5/DC6 (which may turn it off); AUX
  B-D need power well 2. Ports whose wells are off are skipped.

**Which ports:** GMBUS on B, C and D where SFUSE_STRAP says the port is
present. AUX on the same ports, and on A where DDI_BUF_CTL A's init
detected bit is set.

**Decoding** (`skl_edid_parse`):
- Block 0's header and checksum are required.
- From block 0: the PNP vendor, product, serial, week and year,
  version, input type, image size, the name and serial-number text
  descriptors, range limits, and its detailed timings. The first of
  those is the preferred mode.
- Each extension's checksum is checked; one that fails is skipped and
  counted.
- From a CTA-861 extension: whether a vendor-specific data block
  carries HDMI's OUI (00-0C-03), and the extension's detailed timings.
  (Short video descriptors were decoded later, for Stage 5.)

**Testing:** `skld -T` runs these against a made-up DDC device on DDI
B's pins and a made-up DisplayPort receiver on DDI C, with a made-up
two-block EDID. Its preferred mode carries the NUC's monitor's
1280x1024 timings, and its extension has HDMI's block and 1920x1080.
The checks cover:
- GMBUS: both blocks, a NAK on the wrong pins, the bus given back, no
  block 2, and GMBUS left alone while in use;
- AUX: the DPCD, no receiver, both blocks after a DEFER, and the
  segment pointer;
- decoding: both modes' timings and refresh rates, range limits, HDMI,
  a bad extension checksum, a bad base checksum and a missing header;
- `-e` as a whole: two EDIDs found.

### skld -e's waits are bounded by the clock (2026-12-15)

On the NUC, `skld -e -v` died with SIGSEGV before printing any EDID,
during the first GMBUS read (DDI B). The waits counted loop passes:
1000 polls with a 100 µs sleep between them, meant as 100 ms. On Belka
a sleep lasts at least one clock tick (10 ms at HZ 100), so a GMBUS
that never set HW_RDY was waited on for about 10 s. `-e` did not pet
the claim's watchdog (5 s), so the kernel revoked the claim and the
next register read faulted.

The waits now spin on the status register against CLOCK_MONOTONIC: a
whole GMBUS read gets 250 ms (a 128-byte read takes about 12 ms at
100 kHz), one AUX message 10 ms (its own timeout is 1.6 ms), and a
DEFER 500 µs. `-e` pets the watchdog before each port and each block.
A GMBUS that times out reports GMBUS0, GMBUS1 and GMBUS2, to show where
it stopped. Why GMBUS did not answer on the NUC is not known yet.
Volume 12 mentions a GMBUS unit-level clock-gating setting, but the
sentence naming its register did not survive the text extraction.
`skld -T` adds a GMBUS that never becomes ready: the read must give up
within its time and give the bus back.

**On the NUC** `skld -e -v` then read the BenQ RD280U on DDI B over
GMBUS, both blocks, and found no device on DDI C or either AUX
channel; the decode was checked against the raw bytes.

## skld sets an HDMI mode (2026-12-15)

Stage 5 of the Skylake driver. `skld -l` lists the modes the output
the firmware set up can take; `skld -m mode` with `-s` or `-t` sets
one first, and puts the firmware's back on exit.

**Sources:** Intel's Volume 12 (Sequences for HDMI and DVI; HDMI and
DVI PLL enable and disable; Formula and Algorithm for HDMI and DVI DPLL
Programming; Display Buffer Allocation; Watermark Calculations) and
Volume 2c (DPLL_CTRL1/2, DPLL_CFGCR1/2, LCPLL2_CTL, WRPLL_CTL1/2,
TRANS_CLK_SEL, TRANS_DDI_FUNC_CTL, WM_LINETIME, the GT driver mailbox).
CTA-861's timings for the video codes. No driver source was used.

**What is changed, and what is not.** Only the output the firmware set
up: an HDMI or DVI port on DDI B-D, the transcoder of the pipe `skld`
found, and the DPLL (1-3) that clocks the port. The DPLL may be used
by no other port, and no other transcoder may run. The port, its
power wells, the CD clock, the port's buffer translations, the
transcoder's clock select and its DDI function (but for the sync
polarities) are left as the firmware set them, since the port already
runs. What changes: the DPLL's frequency and dividers, the transcoder's
six timing registers, the pipe's source size, WM_LINETIME, and plane 1's
and the cursor's display buffer and watermarks.

**The sequence** is Volume 12's, cut to those registers:
- off: plane 1 and the cursor off (armed, a frame waited); TRANS_CONF
  off and waited on; the DDI function off with no port; the
  transcoder's clock none; the port's buffer off and waited on to
  idle; the port's clock off in DPLL_CTRL2; the DPLL off and waited on
  to unlock.
- on: DPLL_CTRL1's six bits for the DPLL (override, HDMI mode, no SSC);
  CFGCR1 and CFGCR2; all three read back; the DPLL enabled and waited
  on to lock; DPLL_CTRL2 maps the port to it with its clock on; the
  transcoder's clock select; timings, source size, line time, plane
  1's buffer and watermarks; the DDI function with the mode's syncs;
  TRANS_CONF, waited on; the port's buffer on.
- Restoring runs the same two halves with every register as found,
  then plane 1 and the cursor as found. `skl_out_check` compares them
  all; if any differs, `skld` does not ask to keep the GPU running, so
  the claim's end resets it.

**The DPLL** (`skl_hdmi_dpll`): Volume 12's algorithm. The AFE clock is
5 times the pixel clock; the DCO is a divider times that, within +1%
and -6% of a central frequency of 8400, 9000 or 9600 MHz. Even
dividers are tried first, odd only if no even one fits; among them the
one with the least deviation wins, positive and negative counted
apart. A divider is split into P0, P1 (Q) and P2 (K) as Volume 12's
getMultiplier does. The start of Volume 12's list of dividers was lost
in the text extraction; the list used is every divider up to 98 that
getMultiplier can split, which reproduces the visible end of Volume
12's list exactly. For 108 MHz this gives the NUC firmware's own
CFGCR1 0x80000168 and CFGCR2 0x4a5, and for 206 MHz (2160x1440 at 60
Hz) DCO 8240 MHz near 8400, divided by 8.

**The port's limit** is 300 MHz for HDMI (its 3 GHz link at 10 bits a
pixel), and never above the CD clock (one pixel a clock).

**Display buffer and watermarks.** Volume 12's basic single-pipe
layout: the cursor's 32 blocks at the top (860-891) and plane 1's below
(0-859); hence no other pipe may run. The level 0 watermark, for plane
1 and the cursor alike (the same pixel rate, 4 bytes a pixel), is
method 1 with the level 0 memory latency from pcode (mailbox command
6; Volume 12: when level 0 reads 0 us, as on the NUC, 2 us is added to
each valid level), and never less than the firmware's own, scaled to the new pixel
rate. Method 1 is what Volume 12 selects when the buffer holds less
than a line, and is otherwise never less than what it selects, so it
can only fetch early. The lines field is the watermark over the blocks
a line takes. The levels above 0 and the transition watermark stay
off, as the firmware left them. WM_LINETIME is a line's time in eighths
of a microsecond, rounded up.

**Modes** (`skl_mode_list`, `skl_mode_pick`): the mode found (decoded
from the transcoder's timings, the DPLL and the syncs), the EDID's
detailed timings, and the CTA-861 video codes the EDID lists (the
decoder now keeps them) that `skld` has timings for: the common 480p,
576p, 720p, 1080p and 2160p ones. Duplicates and interlaced modes are
dropped. `best` is the preferred mode if it fits the port, else the
largest at 50 Hz or more, the faster among equals. EDID standard and
established timings are not decoded: they would need the VESA DMT and
CVT tables.

**Pipe scalers.** On the NUC the first `-m best` (2160x1440) showed the
whole picture shrunk into a corner, while the monitor reported a
2160x1440 input and 1280x1024 filled the screen. The cause, confirmed
by `skld -d` on the NUC (`scaler 1: on, the pipe into 1280x1024 at 0,0,
control 0x90800000`, the 7x5 mode bound to the pipe): a pipe scaler the
firmware left on at 1:1 for its 1280x1024, whose window then shrank the
new pipe source into 1280x1024. With it off, 2160x1440 fills the screen. `skld` now saves the pipe's scalers (PS_CTRL, PS_WIN_POS,
PS_WIN_SZ; Volume 2c), turns them off while its own mode is shown (a
mode set here is shown 1:1), writes the window size last since that
write arms them, and puts the firmware's back and checks them with the
rest of the mode. `skld -d` prints each enabled scaler.

**Not verified here:** pipe CRCs are not documented in the public
Skylake manuals, so a mode is checked by what `skld` can read: the DPLL
locked, the transcoder running, the frame counter, underruns, GTT and
IOMMU faults, and the user's eyes.

**Testing:** `skld -T` checks:
- the DPLL: 108 MHz gives the NUC's registers; 206 MHz the expected
  dividers; nine clocks from 25.175 to 297 MHz read back within 1 kHz;
- CTA-861 code 16, and method 1;
- the list from the made-up EDID (now with codes 16 and 4) and the
  picks: best, by size, by size and rate, none, and under a clock
  limit;
- a modeset on the made-up GPU (whose transcoders, DPLLs, port buffers
  and pcode now answer as hardware would): timings, source size, DPLL
  lock and mapping, transcoder running with its syncs, port on, plane
  off, display buffer, watermarks and line time; then the mode found
  back and plane 1 as it was;
- refusals: a clock past the port's, a DPLL shared with DDI C, and
  another transcoder running.

## skld drives the blitter's ring (2026-12-15)

Stage 6: `skld` gives the blitter (the BCS, Skylake's copy engine)
commands through a ring, and uses it to draw. `skl_bcs.c`.

**Sources.** Intel's public Skylake manuals: Volume 6 (Command Stream
Programming) for the BCS and ring buffer scheduling, Volume 2c for the
registers (the ring's four at 0x22030-0x2203c, ACTHD 0x22074, HWS_PGA
0x22080, MI_MODE 0x2209c, GFX_MODE 0x2229c), Volume 11 (Blitter) for
the pitch rules. Skylake's Volume 2a (Instructions) is not on Intel's
site nor on x.org's mirror; the command layouts (XY_COLOR_BLT,
XY_SRC_COPY_BLT, MI_FLUSH_DW) are from the Kaby Lake Volume 2a on
x.org's mirror of Intel's manuals, Kaby Lake being the same Gen9
blitter. No driver source was used.

**Ring buffer mode, not execlists.** Volume 6: with Execlist Enable
(GFX_MODE bit 15) clear, the copy engine has no context, and is driven
by the ring's start, control, head and tail registers. Volume 2c says
that bit must change only after a full reset, before any command; so
`skld` does not change it, and refuses if it finds it set. It also
refuses a ring found enabled (someone else's).

**Commands in the ring.** No batch buffers: commands in the ring are
privileged, so every address is a GGTT address (`skld`'s own buffers,
and its status page). A fence is MI_FLUSH_DW with a QWord post-sync
write of the fence's number to the status page; the flush waits for
the blits before it and leaves memory coherent (Volume 2a). The QWord
address is 64-byte aligned, which keeps clear of Volume 2a's note
against QWord writes with address bit 5 set.

**The ring.** 16 KB (4 pages), and a status page, in the cursor's 64
KB slot past the cursor's guard entries, so the layout and the GTT
range are unchanged; the rest of the slot maps the scratch page. A
command never straddles the ring's end (the end is padded with
MI_NOOPs), the tail always lands on a QWord, and a QWord is kept free
so that a full ring never reads as empty. The CPU writes the ring and
reads the status page through the aperture.

**Waking the GT.** The Skylake manuals say only that MULTIFORCEWAKE
(0xa188, masked) is the request and GTSP1's low half (0x130044) the
status. `skld` asks with bit 0, waits up to 50 ms for the grant, and
goes on either way: the ring's registers reading back what was written
is the real test, and on a GPU whose firmware never enabled RC6 (as
on the NUC; nothing in Belka enables it) the GT is awake anyway. `-t`
says which.

**Stopping.** Before `skld` exits, or dies: wait for the head to
reach the tail, set MI_MODE's Stop Rings and wait for Rings Idle, put
the ring's four registers back as found (disabled), clear Stop Rings,
release the wake. Only then is the GTT put back and the claim's
memory freed, so the engine never fetches from memory the kernel has
taken back.

**Not done.** No engine reset (GDRST): a hung blitter is left to the
claim's end, which resets the GPU unless `skld` restored everything.
No interrupts: fences are polled. No tiling: surfaces are linear.

**Tests.** `skld -t` on the GPU: the ring started (and whether the GT
granted the wake), a fence written back, a 200x100 fill exact to the
pixel on the unshown console buffer, a copy, a copy onto itself
overlapping (the engine's backwards case), a fill a pixel along a row
through the ring several times, no IOMMU faults, stopped with the
registers as found; and the GTT check covers the ring and status
pages. `skld -T`: a made-up blitter that runs the ring at each tail
write checks the commands DWord for DWord against Volume 2a's layouts,
fences, 2000 fills round the ring with none across its end, the stop,
and the refusals (execlist mode, a ring found enabled). `skld -s` draws
its colour bars with the blitter, or with the CPU, saying why, if the
ring does not start.

## skld: blitter interrupts, hangs and resets; Kaby Lake (2026-12-15)

Stage 7: the two parts of Stage 6's plan left out, then Kaby Lake.

**Interrupts.** Each fence (MI_FLUSH_DW's QWord write) is followed by
MI_USER_INTERRUPT (Volume 2a). `skld` opens the GPU's MSI
(`gfx_irq_open`); if it has one, `skl_bcs_start` saves and then sets
the blitter's IMR (0x220a8, bit 0 unmasked), GT Interrupt 0's IER and
IMR (0x4430c, 0x44304: bit 16, the user interrupt in the blitter's
half, bits 31:16) and MASTER_INT_CTL's enable (0x44200 bit 31), all
from Volume 2c, and puts them back at the stop. A fence wait checks
the status page, then sleeps on the MSI (`gfx_irq_wait`); on waking
it turns the master enable off, clears GT Interrupt 0's IIR bit
(0x44308) and turns it on again, so that an interrupt still pending
gives the MSI a new edge. With no MSI (or only INTx), fences are
polled as before. Display interrupts left enabled by the firmware may
also wake the waiter; it rechecks its fence each time, so they cost a
loop, not a wrong answer.

**Hangs.** A blitter is hung when the head is short of the tail and
ACTHD has not moved in 100 ms. The reset is Volume 2c's: RESET_CTRL
(0x220d0, masked) Request Reset, wait for Ready for Reset, then GDRST
(0x941c) bit 3, the blitter's soft reset, which the hardware clears
when done. The ring is then set up again, empty, with the engine's
IMR unmasked again. The fences not yet passed read as passed, so no
waiter blocks for ever; their work is lost, and `b_resets` counts the
resets so a caller can tell.

**Testing a hang.** MI_SEMAPHORE_WAIT (Volume 2a: polling mode, as its
workaround requires; a GGTT address, which the privileged ring may
use) holds the engine until a word of the status page equals a value.
`skld -t` holds it on the value 1 for 50 ms, lets it go by writing 1
from the CPU, and checks the MSI woke it; then holds it on 2, which
never comes: the fence times out, the hang is found, the engine reset,
and a fill after the reset checked to the pixel. `skld -T`'s made-up
blitter raises GT Interrupt 0's bit only as the masks allow, honours
the semaphore, and clears the ring's registers and the engine's IMR
on GDRST.

**Kaby Lake.** Its Volume 4 (x.org's mirror of Intel's manuals) lists
the GPU device IDs 0x5902, 0x5906, 0x5912, 0x5916, 0x591a, 0x591b,
0x591d, 0x591e, 0x5926 and 0x5927. Kaby Lake's GPU is Gen9 like
Skylake's, and its Volume 2a's blitter and MI commands are the ones
`skld` already uses; `skld` assumes the display registers it uses are
Skylake's too, without a register-by-register comparison of the two
display volumes. It accepts both and names which it found. Not run on
a Kaby Lake machine.

### The blitter's IMR, set by the engine (2026-12-15)

On the NUC, `skld -t` found GT Interrupt 0's IER and IMR and the master
enable as written, but the blitter's own IMR (0x220a8) still all ones
after the CPU wrote 0xfffffffe to it: MI_USER_INTERRUPT set nothing,
and no MSI came. Volume 6 lists that IMR among the engine's context
registers. So `skld` now writes it from the CPU, and if that does not
read back, has the engine load it with MI_LOAD_REGISTER_IMM (Volume
2a: 0x22 << 23 | 1, the register offset, the value), and if neither
takes, polls its fences. When the engine set it, the stop puts the
found value back the same way, before the ring is stopped. `skld -t`
says which way it was set and what the IMR read; whether the LRI
takes on the NUC is not yet known.

### Outcome: the NUC's blitter fences are polled (2026-12-15)

On the NUC neither the CPU nor the blitter's own MI_LOAD_REGISTER_IMM
changes its IMR (it reads 0xffffffff after both; the LRI did run), so
its user interrupt never reaches GT Interrupt 0 and fences are polled.
Polling costs only the CPU's time while a fence is outstanding, and
the blitter's fences pass in microseconds. Accepted for now; `skld -t`
reports how the IMR was set as information, not as a failure. Not
tried: execlist mode, where the IMR is part of the engine's context;
other write forms; other forcewake domains. The interrupt path stays
in place and is used wherever the IMR does take.

## Input event devices and the USB boot mouse (2026-12-15)

The first step toward a desktop: input for a display server in user
mode. The display server in mind (Ukiyoe) reads input on Linux through
libinput and maps keys with xkbcommon, whose keycodes are evdev's plus
8. So Belka's input devices speak evdev: records of a time, a type, a
code and a value (`struct input_event`), a frame of them ended by
EV_SYN/SYN_REPORT, one device node per keyboard or mouse
(`/dev/input/eventN`). Chosen with the user over Solaris's VUID
firm_events (most System V, but every reader would need a table) and
over a format of Belka's own.

**The numbering.** `sys/sys/input-event-codes.h` is FreeBSD's
`sys/dev/evdev/input-event-codes.h`, unchanged, with its BSD-2 notice:
the types, codes and properties are a de facto interface, and taking
them from a BSD-licensed file keeps Belka clear of GPL headers.
`<sys/input.h>` is Belka's own: the record, `struct input_id`, and the
ioctls a reader needs (EVIOCGVERSION, EVIOCGID, EVIOCGNAME, EVIOCGPROP,
EVIOCGKEY, EVIOCGLED, EVIOCGBIT, EVIOCGRAB), numbered as the BSDs
number them, the length a variable-length one moves in bits 28:16.

**The device** (`sys/dev/input/evdev.c`, `<sys/evdev.h>`). A driver
fills a `struct evdev` (name, ids, the events it may send), registers
it, then sends events (`evdev_push`, from interrupt context too) and
ends each frame (`evdev_sync`). Its queue is a ring of 512 records
under a spin lock; readers see only whole frames. A full ring is
emptied, the frame being sent let go to its end, and the next read
starts with SYN_DROPPED. Keys' and LEDs' state is kept apart from the
queue (EVIOCGKEY is right whatever was lost). Nothing is queued while
nobody has the device open. The opens of one device share its queue,
and the grab is the device's, not the open's: it ends with
EVIOCGRAB 0 or the last close (vnode operations here do not see which
open calls them). Read waits unless O_NONBLOCK (EAGAIN); poll says
POLLIN while a frame is queued.

**devfs** has `/dev/input`, its `eventN` nodes (major 23) made at the
mount for all 32 units and shown once a device registers, so devices
found after the mount appear.

**The USB boot mouse** (`sys/dev/usb/ums.c`): HID class, boot subclass,
mouse protocol. Its report's buttons (left, right, middle, and the side
and extra buttons most mice add) become BTN_* presses and releases, its
signed X and Y bytes REL_X and REL_Y, and a fourth byte, if sent,
REL_WHEEL; it says INPUT_PROP_POINTER. A report with no change sends no
frame.

**USB keyboards** (`ukbd.c`) are input event devices too: each report's
modifier changes, keys let go, then keys pressed, through a table from
HID usages (page 7) to evdev keys. They still type on the console
unless a reader has grabbed them; grabbed, the console sees nothing,
not Caps Lock's LED nor the repeat, which the display server does for
itself. Keys repeat on the console only; no EV_KEY value 2 is sent, as
xkbcommon-based servers repeat for themselves.

**Not done yet:** the HID report parser (non-boot mice, tablets,
touchpads); the PS/2 keyboard and a PS/2 mouse as event devices; LEDs
set by the reader (EV_LED written); per-open queues and grabs; the
headers in the sysroot for programs built outside the tree (the tests
include them by path, as pcitest does).

**Tests.** The kernel self-test drives the event queue (frames, the
state, an overrun, the grab), the mouse's reports and the keyboard's
events (with the grab keeping them off the console), and the self-test
boot finds its three USB keyboards and a USB mouse as event devices.
`usr/tests/inputtest` on the test boot (now with a USB keyboard and
mouse) opens each `/dev/input/eventN`, asks what it is, reads without
blocking, polls and grabs.

## HID report descriptors, and USB HID in the report protocol (2026-12-15)

The boot drivers (ukbd, ums) cover keyboards and mice in the boot
protocol. Everything else HID says what its reports hold in a report
descriptor: `sys/dev/hid/hid.c` parses one (HID 1.11, 6.2.2) into
fields, apart from USB so that I2C HID (laptop touchpads) can use it.

**The parser.** Short items (main, global, local; long items skipped),
Push and Pop, report IDs, usages of 1, 2 or 4 bytes (a 4-byte one
carries its page), usage ranges. A variable main item becomes one
field per value, each with its usage (the list, then the range, then
the last usage again, as HID says); an array item one field of slots,
with its usages kept as a list or as a range's two ends. Each field
knows its report, bit position, size, logical extent (unsigned when the
minimum is not negative: 0xff in one byte is 255), and its innermost
and application collections. Each input report's length is kept.
`hid_get` reads a value, sign-extended if the extent is signed. A
collection left open or an item cut short is refused. The keyboard
usage table moved here from ukbd.c, for both drivers.

**The driver** (`sys/dev/usb/uhid.c`) takes the HID interfaces the boot
drivers leave (probed after them), reads the report descriptor
(GET_DESCRIPTOR, type 0x22, the length from the HID descriptor), and
gives each application collection it knows an event device of its own:
Mouse and Pointer (buttons, relative X/Y, the wheel; absolute X/Y for a
tablet), Keyboard and Keypad, Consumer Control (media keys; AC Pan as
REL_HWHEEL), Digitizer Pen and Touch Screen/Touchpad (tip, in range,
barrel, pressure, X/Y). One device per application, as a receiver with
a keyboard and a mouse behind one interface is two devices to a
display server. Variables that are keys send on a change; relative
axes when not 0; absolute axes on a change. Arrays send releases, then
presses, and a keyboard's ErrorRollOver changes nothing. Event devices
gained absolute axes (`evdev_abs`, `EVIOCGABS`, `struct input_absinfo`).

**Not done:** multi-touch (contact IDs and counts; a touch device sends
its first finger only), so touchpads are not yet usable as libinput
expects them; output reports (keyboard LEDs) for report-protocol
keyboards; report-protocol keyboards do not type on the console (the
boot keyboards still do); boot mice are still taken by ums, losing a
horizontal wheel or more buttons that only their report protocol has.

**Tests.** The kernel self-test parses made-up descriptors (Push/Pop,
an extended usage, an unsigned maximum, a long item, 12-bit signed
axes, a consumer array, a keyboard with ErrorRollOver, a tablet) and
checks the events their reports give. QEMU's usb-tablet (report
protocol, absolute) is attached in both test boots; the self-test boot
counts it, and inputtest reads its X extent with EVIOCGABS.

## Passing descriptors: sendmsg, recvmsg and SCM_RIGHTS (2026-12-15)

A display server and its clients share buffers by passing descriptors
over a local socket. `sendmsg` (260) and `recvmsg` (261) are now
system calls, with the `msghdr` and `cmsghdr` layouts mlibc's
`<sys/socket.h>` already has (its Linux ABI, padding explicit), so that
the CMSG macros programs use work as they are.

**Semantics, on local stream sockets.** SCM_RIGHTS at SOL_SOCKET carries
up to 253 descriptors a message; each is held (a reference to the open
file, as System V's file passing on stream pipes held one) from the
send until it is received or dropped. They ride with the first byte of
the data sent with them (at least one byte; none is EINVAL) and arrive
with the read that starts at that byte. A read stops before the next
byte that has descriptors, so two messages' descriptors never arrive
as one. Descriptors with no room in the control buffer, or no free
slot in the receiver's table, are closed and MSG_CTRUNC set; read() or
recv() at such a byte closes them all; MSG_CMSG_CLOEXEC marks those
received. MSG_PEEK receives none. At most 1024 descriptors wait at one
end (ETOOMANYREFS). The last close of an end drops what waits there.
Descriptors are not passed on sockets over TPI (TCP, UDP), where
`sendmsg` and `recvmsg` take one piece of data; for several, mlibc
gathers or scatters them over sendto and recvfrom, as before. Pipes are
POSIX pipes, not stream pipes, so I_SENDFD and I_RECVFD stay EINVAL.

**Cycles.** A socket in flight in a queue that only it, or other
sockets in flight, can reach is never received or closed: sending an
end of a pair over itself, then closing both, does it. Any user could
exhaust file structures so. `sock_gc()` runs when a descriptor of a
socket in flight is closed, or queued sockets are dropped. It snapshots
the sockets in flight, finds those whose every reference is a queue's
(or a connected socket() file's, itself in the snapshot), marks live
whatever a live end's queue holds, and drops the queues of the rest,
breaking each cycle. Only a receive moves a reference out of a queue,
and each bumps a count: a pass that sees it move drops nothing. A
listener's pending connections are not followed (a listener sent over
one of its own pending connections stays). See lock-order.md for
`rights_lock` and `gc_lock`.

**Tests.** libctest passes a pipe's ends and checks they work, two
messages' descriptors arriving apart, MSG_CTRUNC, read() closing them,
MSG_CMSG_CLOEXEC, a child receiving one, a passed socket staying
usable, and three cycles; the kernel's self-test then finds no open
file left over.

## Shared memory: /dev/shm, tmpfs shared mappings, msync (2026-12-15)

A client draws its window into memory it shares with the display
server: it makes a POSIX shared memory object (`shm_open`, then
`shm_unlink` at once, so it has no name), sizes it, maps it, and passes
the descriptor over the server's socket (SCM_RIGHTS), which maps it
too. To make that work:

- **/dev/shm.** mlibc's `shm_open` (musl's) opens files in `/dev/shm`.
  devfs gains an empty `shm` directory, and vfstab mounts a tmpfs over
  it at boot, opened to all (1777) by `mountall` as `/tmp` is.
- **tmpfs maps shared and writable** (VFS_MAPWRITE). Its pages are its
  storage (kept, never on the cache list), so a write fault maps the
  page writable with nothing to write back. A mapped file may now grow,
  as a client grows its buffer pool while it is mapped; shrinking one
  still fails ETXTBSY, as a mapped page is held. (POSIX would let it
  shrink and fault the pages past the end; that waits until a client
  needs it.)
- **msync** (262), which programs writing through shared mappings call
  (the native ld's libelf now does, its output on /tmp): MS_SYNC writes
  back each file a shared mapping in the range maps (VOP_PUTPAGE, the
  whole file); MS_ASYNC leaves it to the flusher; MS_INVALIDATE has
  nothing to do, as mappings and read() and write() share pages. An
  unmapped range is ENOMEM.
- `MAP_SHARED | MAP_ANON` memory was already shared across fork.

**Tests.** shmtest (test-boot): an object shared by name with a child;
one unlinked, passed over a socket, drawn into by the receiver, grown
while mapped and mapped larger, shrinking refused while mapped; msync;
shared anonymous memory across fork. utiltest checks /dev/shm is
mounted.

## skld serves the display protocol (2026-12-15)

Stage 8 of the Skylake driver: `skld -S` makes the display a service a
display server (Ukiyoe) drives, as DRM's mode setting and dumb buffers
do on Linux. The choices, the user's:

- **A generic protocol** (`usr/lib/libdisplay`): `display.h` defines
  the messages and a client library; skld serves it first, and rv100d
  or a QEMU driver could later, so Ukiyoe's Belka backend targets the
  protocol, not skld. A local stream socket, `/var/run/display` by
  default; a header (type, length, sequence, error) and a body; a
  reply echoes its request's sequence; events have sequence 0; a
  buffer's descriptor rides with its reply (SCM_RIGHTS).
- **Scanout buffers, no copy.** A buffer is the GPU claim's own DMA
  memory, exported (`PCIIOC_DMAEXPORT`) and passed to the client, which
  maps it cached and draws into it. Each is its own allocation, put in
  a buffer slot's GTT entries, so a client never holds skld's other
  pages (the console's buffer, the cursor, the blitter's ring). The
  display engine does not snoop the CPU's caches: a present names its
  damage, and skld writes back those lines (CLFLUSH) before arming the
  surface. A present is mailbox-like: it arms at once, and the client
  is told (`DSP_EV_PRESENTED`) when the surface is live; one replaced
  before then is never said to be shown.
- **One master.** One client drives the display; another's first
  request is answered EBUSY. When it goes, skld shows the console's
  buffer (lent to the kernel console all along, which also shows it at
  a panic) and frees its buffers.
- **Started by a display manager**, not rc.d. There is none yet; skld
  stays in the foreground, its socket the owner's (0600) or a group's
  (`-g`, 0660).

**The modes offered** are those skld can set (`skl_out_fits`: the
port's clock, at most 300 MHz on HDMI, and a linear plane that large),
as a display server would otherwise pick a monitor's preferred mode
it cannot have: the NUC's BenQ RD280U prefers 3840x2560 at 519 MHz.
Its preferred flag then goes to the mode `-m best` picks. A mode is
kept by value, not by its place in the list, when the display is
taken again in it.

**Limits:** one output (the pipe the firmware set up), two buffers of
the mode's size, XRGB8888, no scaling. A mode change tears the display
down to the firmware's state and takes it again in the new mode, as
`-s` and `-m` do, and needs the buffers freed first (EBUSY). Flips are
found by polling the live surface (2 ms while one waits), as the
display's interrupts are not used yet. A client that stops halfway
through a request holds the service.

**Testing:** `skld -S -F` serves the made-up GPU of `skld -T` (its
registers, EDID and GTT in memory, buffers from /dev/shm), and
`disptest` (test-boot) drives it through libdisplay: the output and
modes, setting the current one and being refused others, buffers made
and refused (wrong size, a third), presents and their events, the
cursor, freeing the shown buffer, a second client refused, a new one
taken once the first has gone, and the socket removed at exit. The
real GPU's path (DMA buffers in the GTT, flips, mode changes) runs only
on the NUC.

## ukdm, Ukiyoe's display manager (2026-12-16)

`ukdm` starts the display driver (`skld -S`), shows a graphical login
on it, and starts the user's session. The choices, the user's:

- **Its own greeter**, drawn through libdisplay and not depending on
  Ukiyoe: a bevelled panel (host name, login, password, a message), the
  console's misc-fixed 8x13 font (doubled on screens of 1400 lines or
  more), the hardware cursor an arrow. Every `/dev/input/eventN` is
  grabbed while it shows, so keys do not also type on the console; a
  US keyboard's layout. It redraws the whole screen into the buffer not
  shown and presents the panel's rectangle, only once the last present
  is shown.
- **The session inherits ukdm's connection.** Before the session
  starts, the greeter's buffers are freed and the cursor hidden (a
  final request reads the events before it), the input let go, and the
  connection is put at descriptor 3, which `DSP_FD` names; libdisplay's
  `dsp_open(NULL)` takes it (`dsp_open_fd`). skld's socket stays
  root's (0600) and skld takes one client, so the session's display
  server is the only one that can drive the display, and nothing else
  connects while it runs. ukdm closes its own copy, so when the session
  and its process group are gone skld sees the client go, shows the
  console's buffer and frees the session's buffers; ukdm then connects
  again.
- **`~/.session`, else the configuration's `session`** (`sh -c`), run as
  the user (initgroups, setgid, setuid, and a check that root cannot be
  regained), in their home, in a session of its own, with HOME, USER,
  LOGNAME, SHELL, PATH and DSP_FD only, its output in
  `~/.session-errors`. When its first process ends, the process group
  is sent SIGTERM, then SIGKILL. With neither, the greeter says there
  is no session.
- **Started by rc.d** (`ukdm=YES`, off by default), after LOGIN.

Logins are checked against /etc/shadow as login(1) does (libcompat's
crypt): expired accounts, and passwords that must be changed, are
refused with a message, as the greeter cannot change a password. A
login refused costs a second. If the driver ends, ukdm ends the session
and starts it again, no sooner than five seconds after the last start.

**Not yet:** utmpx/wtmpx records; other keyboard layouts; more than the
driver's one output; a shutdown or reboot button.

**Testing:** `dmtest` (test-boot) runs `ukdm -f -i FIFO` on skld's
made-up GPU and types evdev records into the FIFO: a wrong password
refused and logged, the right one starting a session (dmtest again, as
the test user) that checks its uid, home, session, descriptors and
DSP_FD, and draws and presents through the handed-over connection; a
second connection refused meanwhile; the greeter back afterwards; and
SIGTERM ending ukdm and skld. The real GPU and real keyboards and mice
are the NUC's to try.

## Ukiyo-e on Belka (2026-12-16)

Ukiyo-e 0.1.0, Setsuna Software's display server, desktop and toolkit,
is in contrib/ukiyoe, with the changes Belka needs, all meant for
Ukiyo-e itself (contrib/ukiyoe/README.belka lists them). ukdm moved
there from usr/sbin/ukdm: it is Ukiyo-e's display manager now, built
from the same sources Ukiyo-e ships.

- **Built by Belka's make files** (mk/ukiyoe.mk), not CMake, which
  would be the build's only use of it: the build-host tools (ukfontc,
  ukunigen) with the host compiler, the fonts compiled into
  build/ukiyoe-fonts, chestrc and filetypes compiled in with od and
  awk, the libraries as archives, and the programs (ukiyoe,
  ukiyoe-hello, -demo, -files, -open, ukdm) static. The C++ binding,
  the gallery and Ukiyo-e's own tests are left out until Belka has a
  libstdc++.
- **The Belka backend** drives skld's display service through
  libdisplay: ukdm's connection ($DSP_FD) or the driver's socket; the
  preferred mode, else the current one when the driver refuses it (the
  made-up GPU keeps its mode); two buffers, the changed rows copied and
  named as the present's damage so the driver writes back only those
  cache lines; one present in flight, the next only after
  DSP_EV_PRESENTED; the hardware cursor. If the driver goes, the server
  quits, which ends the session.
- **Input is evdev**, every /dev/input/eventN, grabbed and scanned
  again every two seconds, read when the server's loop asks (every 8
  ms): Belka has no epoll or kqueue, and the server polls one
  descriptor. Key repeat is the backend's own. Keys go through a
  built-in US layout, as ukdm's do; there is no xkbcommon here.
- **The socket's folder.** Belka has no XDG_RUNTIME_DIR, so the server
  listens in /tmp/ukiyoe-UID. The server makes it 0700; server and
  clients refuse it unless it is a folder (not a link), the user's own
  and closed to group and others, so another user cannot make it first
  and take connections.
- **__belka__ is defined** for Ukiyo-e's sources: host GCC defines
  __linux__ too, Clang's ELF target does not, and Ukiyo-e asks for
  _GNU_SOURCE (mlibc follows glibc) and SO_PEERCRED by them.
- **The images** have Ukiyo-e's programs in /usr/bin, its fonts (with
  their OFL licences), chestrc and filetypes in /usr/share/ukiyoe, and
  its guides in /usr/share/doc/ukiyoe. The fonts are about 23M; the
  128M root image holds them.

**Not yet:** layouts other than US; Ukiyo-e's own tests on Belka;
Ctrl+Alt+Fn, as Belka has no VTs to switch.

**Testing:** `uktest` (test-boot) runs ukiyoe --backend belka on skld's
made-up GPU, with a FIFO as its keyboard ($UKIYOE_EVDEV): the private
socket folder, ukiyoe-hello's 30 frames paced by the driver's
presents, a second server refused the display, Ctrl+Alt+Backspace
ending the server cleanly, and its --dump the display's size and not
blank. `dmtest` logs in a second time with a session that is ukiyoe,
which runs ukiyoe-hello and ends with Ctrl+Alt+Backspace, the greeter
coming back. The real GPU, keyboards and mice are the NUC's to try.

## Input devices: an open's own queue, revoking, and the session's devices (2026-12-16)

Ukiyo-e's server, run by ukdm as the user, could not open
/dev/input/eventN, which devfs makes root's, mode 0600; the earlier
tests ran it as root or gave it a FIFO open to all. Giving the session
its devices needed the kernel's evdev changed first: its opens shared
one queue, and a grab only kept a keyboard from the console, so a
process left from a session with a device open would have taken a
share of the next login's keys.

- **Each open is a client** with a queue of its own. devfs makes each
  open of /dev/input/eventN a private vnode (as ptmx's opens are)
  holding the client, freed with the file's last reference; the node
  itself is only looked up, opened and chowned.
- **A grab is an open's.** Events go to the grabbing client alone; a
  second grab is EBUSY, another open's EVIOCGRAB, 0 is EINVAL, and the
  grabber's close ends it. A frame being sent is lost to the others
  when a grab begins and skipped by them when it ends, so that no one
  reads half a frame.
- **EVIOCREVOKE, 0** ends the open it is made on: ENODEV for reads and
  ioctls, POLLHUP (and POLLERR to an open for writing, as poll gives
  it), its grab ended. **EVIOCREVOKEALL**, Belka's (0xb0), does that to
  every other open of the device and is the superuser's alone. A
  revoke is of the open, not the file system node, so revoke(2) was not
  needed.
- **ukdm** chowns each device to the user (mode 0600) as the session
  starts, gives the ones that come later each second while it runs,
  and makes them root's again when it ends, as Solaris's logindevperm
  does for the console's devices. Before the greeter grabs a device it
  revokes every other open: a process left from the session can then
  neither read the login nor hold the grab. At its start ukdm makes the
  devices root's, in case a session's were left by a crash.

Device slots are never reused (units are only added), so a node keeps
no owner from an earlier device.

**Testing:** evdev's self-test reads two clients, the grab's frames
and its ends, and revoking (EPERM without privilege, ENODEV, POLLERR |
POLLHUP from evdev_poll); inputtest revokes through devfs on the
QEMU keyboard, mouse and tablet, as root and as another user; dmtest
checks the keyboard is the user's during the Ukiyo-e session and
root's after it.

**Open:** on the NUC the keyboard worked in a user's Ukiyo-e session
while the mouse did not, which the old permissions do not explain;
the NUC is to try again with this change. A process left from a
session can still hold ukdm's display connection (descriptor 3) after
the session's process group ends.

## USB mice by their report descriptors (2026-12-16)

On the NUC a mouse with two HID interfaces had its boot interface taken
by ums, which asks for the boot protocol and then reads reports as a
byte of buttons and signed bytes of X and Y. The pointer did not move
with the mouse and drifted when a button was pressed: the mouse stayed
in the report protocol, whose reports (a report ID, more buttons,
wider axes) ums misread as the boot layout.

Mice now go to uhid first, as other systems decode mice in the report
protocol: a boot interface is asked for the report protocol
(SET_PROTOCOL, 1) and read as its descriptor says. ums takes a boot
mouse only when uhid cannot use its descriptor. Keyboards still go to
ukbd, which feeds the console. QEMU's boot mouse is now uhid's; uhid's
self-test already decodes a mouse with a report ID and 12-bit axes.

## Belka 0.3-CURRENT (2026-12-16)

The release is 0.3 (BELKA_RELEASE), still CURRENT: since 0.2 Belka has
a display driver in user mode (skld) with libgfx and libdisplay, input
event devices for USB HID keyboards and mice, ukdm, and Ukiyo-e's
desktop. utiltest now checks uname -r and -v.

## epoll (2026-12-17)

An epoll-like call set with Linux's names, numbers and `struct
epoll_event` layout, so mlibc's linux-epoll option and existing code
work unchanged. Syscalls 263-265: `epoll_create(flags)`, `epoll_ctl`,
`epoll_wait(epfd, events, max, ms, sigmask)` (the mask held for the wait,
as `pollsys`).

**On poll's machinery.** A `struct polldat` gains a wake function and
argument (poll's own sets a pollstate fired; epoll's queues an item), and
moves to `<sys/poll.h>` with register and unregister. Poll's per-file
filtering (open for reading or writing; asked-for events plus POLLERR
and POLLHUP) becomes `poll_file()`, shared by both.

**Objects.** An instance is a vnode (VNON, spec attributes, mode 0600)
holding its items, a ready list (spin lock `ep_slock`, waiters on
`ep_sv`) and its own poll head, so poll() and select() work on it. An
item is keyed by (file, descriptor), holds no reference to the file, and
stays registered on the file's poll head from ADD to its removal; a
wait that finds the head changed registers again.

**Lifetime.** A file lists its items (`f_epitems`); its last `frele`
removes them before `VOP_CLOSE`. A global `epoll_lock` (mutex) is taken
by ctl, by that removal and by an instance's teardown, before the
instance's `ep_mtx`; waits take only `ep_mtx`, held across their
`VOP_POLL` calls, so no file goes away under one. As on Linux, closing
one of several descriptors for a file leaves its registration.

**Semantics.** Level-triggered by default, EPOLLET and EPOLLONESHOT (a
disarmed item stays until MOD or DEL). A wakeup marks an item ready; a
wake during a scan marks it to be looked at again, so none is lost.
Wakeups carry no event mask, so an edge-triggered item may be reported
again after a wakeup for another reason. EPOLLWRNORM and EPOLLWRBAND
(0x100, 0x200) translate to POLLOUT and Belka's POLLWRBAND (0x100).
EPOLLRDHUP is never reported; EPOLLEXCLUSIVE and EPOLLWAKEUP are
accepted and ignored. Adding an epoll instance is EINVAL (no nesting,
so the poll-head order below has no cycle); a file with no poll head
(regular files, directories) is EPERM, as on Linux. At most 65536 items
an instance (ENOSPC); a wait returns at most 256 events.

**Lock order.** A watched object's poll head lock, then `ep_slock`, then
the instance's own poll head lock (innermost of poll heads: an instance
is never watched). `epoll_lock`, then `ep_mtx`, then whatever the
watched objects' `VOP_POLL` takes.

**Not asked, not lost.** A wait that takes fewer events than there are
ready items puts the ones it did not ask back at the front of the list
and the level-triggered ones it reported at the end, so the next wait
takes the others: no item is starved by a small `maxevents`.

**mlibc.** `abis/belka/epoll.h` is Linux's but for EPOLL_CLOEXEC
(Belka's O_CLOEXEC, 0x800000); the linux-epoll option alone of the Linux
options is on, with the three sysdeps. The ABI check compares the
constants and the event's size and layout.

**Tests.** `epolltest` in the process self-test: create and its flags,
ctl's errors, level, edge and one-shot items, pipes and sockets, a
hang-up, the last close removing a registration while a duplicate keeps
it, an instance closed with items, waits woken by another process,
timeouts, signals and the wait's mask, a small `maxevents`, and `poll`
of an instance.

**Ukiyo-e.** The Belka backend's `fd()` is an epoll set of the driver's
descriptor and the input devices', and `dispatch()` reads the devices it
reports, so an idle desktop no longer wakes every 8 ms: only for the
two-second look for new devices and a held key's repeat. A device epoll
refuses (a regular file), or a test's FIFO once its writer has gone (a
hang-up that never ends, which would keep a level-triggered set ready),
is read by looking every 8 ms as before.

**Not yet.** Process descriptors (a child's exit as an event, for ukdm
and the Ukiyo-e server, which look once a second), timer descriptors,
and hot-plug notice for `/dev/input` are left until something needs
them.

**The USB self-test.** Since uhid probes before ums (2026-12-16), QEMU's
mouse is uhid's, as the tablet is: the device self-test now expects no
ums device and two uhid ones.

## Process descriptors (2026-12-17)

`pidfd_open(pid, flags)`, `pidfd_send_signal(fd, sig, info, flags)` and
`pidfd_getpid(fd)`, as Linux has them (calls 266-268): a descriptor that
names one process for as long as it is open, readable once the process
has exited, so poll and epoll can wait for a child's exit with
everything else.

**Linux's, not FreeBSD's.** `pidfd_open` takes a process that already
exists, so a program that forks adds one call; FreeBSD's `pdfork`
replaces `fork`, and closing its descriptor kills the child.

**One handle a process.** Every descriptor for a process shares one
`struct prochandle`, made by the first `pidfd_open`: its id, an exited
mark, a poll head, and the process until it is freed (under
`proctree_lock`). The process holds a reference until `proc_free`, each
descriptor's vnode one until its last close. `proc_exit` marks it
exited as the process becomes a zombie, and wakes its pollers;
`proc_free` detaches it. A descriptor for a zombie is readable at once.

**Semantics.** Close-on-exec always; `PIDFD_NONBLOCK` is the only flag.
Any process but a system one (ESRCH). `pidfd_send_signal` is kill's
path for one process (`kill_proc_locked`, now shared): its permission,
and ESRCH for a zombie or a freed process, so a descriptor never
signals another process that took the id. `info` must be NULL and
`flags` 0. `pidfd_getpid` is ESRCH once the process is reaped; the
descriptor stays readable.

**Not taken.** `waitid(P_PIDFD)`: Belka's mlibc has no `waitid` (waitpid
is `waitsys`), and System V's `P_SID` is Linux's `P_PIDFD` value. A
child's id cannot be reused until its parent reaps it, so waiting by id
is already safe for the parent.

**mlibc.** Its pidfd wrappers belong to its whole Linux option, which
Belka does not take; Belka's sysdeps have `<sys/pidfd.h>` and the three
calls of their own. The ABI check compares `PIDFD_NONBLOCK`.

**Users.** The Ukiyo-e server opens a descriptor for each program it
starts and polls them with its other descriptors, so a desktop with
programs running no longer wakes once a second to look for exits; a
child without one (another system) is still looked for each second.
ukdm keeps its one-second wait in a session: it hands newly plugged
input devices to the session then too, and SIGCHLD already cuts it
short.

**Tests.** `pidfdtest` in the process self-test (errors and flags, a
child's exit seen by poll and epoll, a zombie, signals, reaping, a
parent's descriptor, many made and closed); uktest checks that a
program the server starts is reaped and its status logged.

## The XFS recovery self-test overran its payload (2026-12-17)

`make TOOLCHAIN=clang test` timed out in the XFS buffer replay test: its
loop over four faults never ended. The fourth fault's log record (a
buffer item of two chunks and another of one) is 532 bytes, built in a
512-byte `payload` on the stack. Clang inlines the image builder into
the test, so the 20 bytes past it landed on the loop's counter; with
GCC's frame they landed somewhere unused. Only the test was wrong, not
recovery.

Every builder's payload is now `RECOVERY_PAYLOAD` (1024) bytes, and
`recovery_test_record_sized`, which every payload goes through, checks
the length against it, so an overrun is reported instead of silently
writing someone else's stack. The largest self-test frame is still the
record writer's 4 KB, well within the 16 KB boot stack. With this the
Clang self-test passes, and epolltest and pidfdtest run under Clang.

## POSIX semaphores and message queues (2026-12-17)

**Semaphores** are mlibc's, over Belka's address waits
(`_lwp_addr_wait`, `_lwp_addr_wake`), which now meet across processes:

- **Shared waits.** A wait's key is what the word is, not where: in a
  `MAP_SHARED` mapping, the file's vnode (or the shared anon map) and the
  offset in it (`segvn_shared_key`); otherwise the address space and the
  address, as before. Processes that map the same word at different
  addresses meet. The LWP semaphores (`_lwp_sema_*`) share the keying.
  A key is not held: a waiter whose mapping goes while it sleeps is
  ended only by its timeout, a signal, or a spurious wake.
- **`sem_init(sem, 1, n)`** works in shared memory (mlibc refused it).
- **Named semaphores** (`sem_open`, `sem_close`, `sem_unlink`) are
  files in `/dev/shm`, as `shm_open`'s objects are: `/name` is
  `/dev/shm/sem.name`, one `sem_t` that each opener maps shared. A new one
  is made under a temporary name, initialised and then linked to its
  name, so nobody opens it half made. Opening one again in a process
  gives the same address (POSIX asks it), so mlibc counts its mappings by
  file, up to 256 (`_POSIX_SEM_NSEMS_MAX`).

**Message queues** are the kernel's (the user's choice over illumos's
userland queues in shared memory): a queue is a vnode of its own, as an
epoll instance is, and a queue descriptor a file descriptor, so poll and
epoll wait on queues with everything else. Calls 269-274: `mq_open`,
`mq_unlink`, `mq_timedsend`, `mq_timedreceive`, `mq_notify`,
`mq_getsetattr` (`sys/mqueue.h`).

- **Names** are a flat table, not a file system (Linux mounts one; that
  waits until something wants to list queues). A name is up to 255 bytes
  with no `/` past its first. The table holds each named queue; an
  unlinked one lives until its last close.
- **Messages** are kept highest priority first, in order within a
  priority (`MQ_PRIO_MAX` 32), each allocated when sent, so a queue
  costs what it holds. Limits are fixed at creation: at most 256
  messages of 64 KB, defaults 10 of 8 KB (Linux's); 256 queues named.
- **Access** is the queue's mode against the opener, as for a file; only
  its owner or root unlinks it. Descriptors are closed on exec.
- **Timeouts** go to the kernel relative, as every other Belka wait;
  libc measures the absolute one against `CLOCK_REALTIME`. A bad one is
  refused only if the call would wait, as POSIX says.
- **Notification** registers one process at a time, which is sent its
  signal (`SI_MESGQ`, with its value) when a message reaches the empty
  queue and no receiver waits, once. The registration names the process
  by its process descriptor handle (`proc_handle_hold`, exported from
  `sys_pidfd.c`), never its id, so it lapses when the process exits and
  can never signal another that took the id; it also goes when the
  process closes the queue's file for the last time. `SIGEV_THREAD` is
  refused (EINVAL): it needs a libc thread waiting for a signal on the
  caller's behalf, which nothing has asked for yet.
- **mlibc** had `mq_open`, `mq_unlink`, `mq_getattr` and `mq_setattr`
  over sysdeps, and an `mq_receive` that returned 0. Its generic code
  gains `mq_send`, `mq_timedsend`, `mq_timedreceive`, `mq_notify` and
  `mq_close` over three new sysdeps (`MqTimedSend`, `MqTimedReceive`,
  `MqNotify`), and `mq_receive` returns the length; Belka's sysdeps
  implement them all.

**Tests.** mqtest (process self-test, which now mounts a tmpfs on
`/dev/shm` as vfstab does): unnamed semaphores in shared anonymous memory
across fork, a sleeping waiter, timed waits, a thousand round trips;
named semaphores' errors, same-address reopening, a child posting by
name; queues' errors and limits, priority order, non-blocking and timed
calls, read- and write-only descriptors, unlink while open, poll and
epoll, a hundred messages through a two-message queue to a child,
notification and its lapsing, another user refused, and 1280 queues made
and closed. The ABI check compares `struct mq_attr` and `SI_MESGQ`.

## Core files, and pstack (2026-12-17)

A process killed by a signal whose default action dumps core (System
V's eleven: SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGEMT, SIGFPE, SIGBUS,
SIGSEGV, SIGSYS, SIGXCPU, SIGXFSZ) now writes `core` in its current
directory, and its status says so (CLD_DUMPED, `WCOREDUMP`). Until now
they ended CLD_KILLED with nothing left. `kern/kern_core.c`; the layout
is in `<sys/core.h>`.

- **When.** Not if RLIMIT_CORE is 0 (it defaults to unlimited, as on
  System V), nor if the process runs set-id (its real, effective and
  saved ids differ), nor if another LWP is already ending or forking the
  process. A core that cannot be written leaves the status CLD_KILLED.
- **Where, safely.** `vn_open_core` makes `core` mode 0600 with the
  process's credentials, or takes an existing regular file of its
  effective user with one link, which it empties. A symbolic link is
  never followed, so nobody can plant `core` to have a crashing root
  process write over another file. (`open` itself has no O_NOFOLLOW
  yet; this is the kernel's own path.)
- **Stillness.** The LWP taking the signal parks the others as forkall
  does (`lwp_rendezvous`), so every LWP's registers and the address
  space hold still while the core is written; the caller's live FPU
  state and %fs base are saved first (`md_core_lwp`).
- **The format: ELF, with Belka's notes** (the user's choice over
  borrowing another system's): `ET_CORE`, a `PT_NOTE`, and a `PT_LOAD`
  per mapping with its protection. Notes named `BELKA`: the process's
  /proc `prpsinfo`, then per LWP (the one that took the signal first,
  with `pr_cursig`) its /proc `prstatus` with its registers, and its
  floating-point state (512 bytes, FXSAVE's layout). Since the layouts
  are Belka's and not Linux's, no host debugger reads the registers;
  any ELF tool reads the memory.
- **What is dumped:** writable and anonymous mappings, a page at a
  time, read through the process's own address space. Mappings of files
  not writable now (text, read-only data) are left to the files, with
  their protection still given; so is what relocation wrote before
  making data read-only. Device memory and unreadable mappings are not
  dumped. Pages of anonymous memory never touched are holes, so a large
  untouched reservation costs nothing. RLIMIT_CORE leaves out whole
  mappings past it, so the file is always well formed; if not even the
  notes fit, there is no core.
- **Not yet:** the auxiliary vector and the list of mapped files (a
  debugger finding shared libraries needs them), a choice of name or
  directory (`core.PID`, a central directory), and cores of system
  processes.

**pstack** (`usr/bin/pstack`): `pstack core [program]` prints the
command, the signal, and per LWP the registers and the calls on the
stack. It follows frame pointers while they make sense; where code was
built without them (-O2 drops them on x86-64) it shows instead the words
on the stack that point into code, marked `?`, skipping function starts
(pointers, not return addresses). Addresses are named from a non-PIE
program's symbols; a PIE's load address is not in the core yet. Only
core files are read, not live processes.

**Tests.** coretest (process self-test): a two-LWP child's SIGSEGV core
read back: the ELF header and segments, the notes, the faulting %rip
and %rsp, the FPU's MXCSR, markers in data, heap, stack and an anonymous
mapping, an untouched page as zero and a hole, text left out, pstack's
report (the signal, both LWPs, the faulting function and its caller);
an existing core replaced; abort(); and no core for RLIMIT_CORE 0, a
non-dumping signal, a set-id process, a symbolic link, a second link,
another user's file, or a limit too small for the notes, while a small
limit leaves mappings out. The self-test's `segv` now ends CLD_DUMPED.

## Unplugged input devices (2026-12-17)

An unplugged USB keyboard, mouse or HID device used to stay registered:
its `/dev/input/eventN` remained, readers blocked forever, and the unit
was never reused. Now the device goes.

- **The USB side.** xHCI keeps a device's memory after a disconnect, as
  before, but now also tells the class drivers. A driver registers a
  callback with `usb_on_detach` (up to `USB_MAXDETACH` per device, one
  per interface's driver). `xhci_detach` runs the callbacks on the
  controller's explore thread, after the device is marked gone and once
  no interrupt-pipe callback is still running: each one in progress is
  counted (`ud_calls`), and none starts once the device is gone. A
  driver's report callback and its detach therefore never overlap, and
  the detach may free what the callback used. A hub's children are
  detached first, as before.
- **The input side.** `evdev_unregister(ev, release)` removes the
  device from the table, so its node leaves `/dev/input` and the lowest
  free unit goes to the next device registered. It revokes every client
  (as EVIOCREVOKE does: `read` gives ENODEV, `poll` POLLERR | POLLHUP,
  and a grab ends) and drops events pushed after it. A reference count
  covers the registration and each client. `release(ev)` runs when the
  last one goes: at once if nobody has the device open, otherwise at
  the last close. An open takes its reference under the table lock
  (`evdev_hold`), so a device being unplugged during an open is either
  never seen or seen already revoked.
- **The drivers.** uhid frees its parser state at detach and each event
  device at its release. ums's event device is embedded in its softc,
  which goes at the release. ukbd stops a held key's repeat, gives up
  its event device, and wakes its thread, which frees the keyboard and
  exits; the console simply stops getting its keys.
- **Readers.** `/dev/input` readdir skips free units instead of ending
  at the first one. Ukiyo-e's Belka backend already drops a device
  whose read fails and finds new ones every two seconds, so it handles
  an unplug and a replug with no change. Hot-plug notice (an event for
  a new device) is still not provided.

**Tests.** evdev's self-test unregisters a device while a client holds
it mid-frame with a grab. It checks that the unit is free and cannot be
opened, that the grab ends, that later events are dropped, that the
reader gets ENODEV and POLLERR | POLLHUP, that the next device takes
the unit, and that the release comes at the last close (or at once with
no reader). The device self-test then unplugs QEMU's USB mouse for real
while holding a reader. `tools/qemu-test.sh` gained `QEMU_MONITOR`
("text|command" lines), which waits for the kernel's request in the
serial log and sends `device_del usbmouse` to QEMU's monitor with
socat. The reader sees the hang-up, and the unit is gone.

## Time zones, and setting the clock (2026-12-17)

Local time was UTC or a POSIX `TZ` string only: there was no zone data,
and mlibc's `localtime` knew no history. Belka now ships the IANA time
zone database and its own compiler for it, mlibc reads the compiled
files, and the clock can be set to the nanosecond, from NTP servers if
wanted.

- **The data.** `contrib/tzdata` is IANA's tzdata2026f, as released
  (public domain): the zone sources, the `.tab` tables, `version`, and
  `README.belka` with where it came from and its checksum. Only the main
  form is compiled (not `backzone`), with `backward`'s links, as most
  systems ship it. Leap seconds are not: the clock counts POSIX time.
- **zic.** `usr/sbin/zic` is Belka's own compiler (MIT), written from
  RFC 8536 and the documented zic input format, since IANA's tzcode is
  not run in the build. It reads Rule, Zone and Link lines (Leap and
  Expires are refused) and writes version 2+ TZif: a v1 block with no
  transitions, the 64-bit data, and the POSIX TZ footer for the times
  after the last transition. Links are hard links. It is built twice:
  for the host, to compile `build/zoneinfo` (and the test zones, in
  `build/tz-test`, which go into the test image as `/p/tz`), and for
  Belka, as `/usr/sbin/zic`. Checked against the host's reference zic
  over all 485 zones, 1800-2400 (and, from the vendored sources, with
  `zdump -V`): no differences.
- **The image.** `/usr/share/zoneinfo` holds the compiled zones and
  tables; `/etc/localtime` is a link to `UTC`, to be pointed at the
  zone wanted. The licence goes in `/usr/share/licenses/tzdata`.
- **mlibc.** `tzset` reads `TZ`: unset is `/etc/localtime`, empty is UTC,
  `:name` or a name is a file under `$TZDIR` or `/usr/share/zoneinfo`
  (an absolute path as it is; names that climb out with `..` are
  refused), and a POSIX string otherwise; anything that will not do is
  UTC. Files are TZif v1 or v2+ (the 64-bit data and the footer). The
  zone is cached by the `TZ` value, and `tzset` (not `localtime_r`)
  looks again if the file changed (device, inode, size, mtime).
  `tzname`, `timezone` and `daylight` follow tzcode: the latest
  standard and DST types, then the footer's. `mktime` finds every
  instant the wall time names under the zone's offsets nearby, takes
  the one of the `tm_isdst` asked for, and for a time in a gap with
  `tm_isdst` -1 uses the offset before it, as glibc does. A POSIX rule
  whose DST runs all year (`EST5EDT4,0/0,J365/25`) is DST throughout,
  as RFC 8536 says.
- **Setting the clock.** The time of day was the boot time in whole
  seconds plus the high-resolution clock, set by `stime` (UnixWare's
  25) only. It is now `boottime_ns`, nanoseconds since 1970 at
  `gethrtime()` 0 (good to 2262), and the new `clock_settime` (275,
  `CLOCK_REALTIME` only, the superuser's) sets it to the nanosecond;
  `stime` sets it to the second. Either also writes the real-time clock
  (`md_rtc_set`, in UTC and the RTC's own BCD or binary, 12- or 24-hour
  form, with updates held off), so the next boot starts from it. mlibc's
  `clock_settime` and `settimeofday` use it.
- **ntpdate.** `usr/sbin/ntpdate` is an SNTP client (RFC 4330/5905) of
  Belka's own, for now, until a daemon that keeps time is wanted. It
  asks each address of each server a few times, takes only a server's
  synchronized answers that carry back the random cookie sent as the
  request's transmit time, and steps the clock by the offset of the
  answer with the least delay (`-q`: only shows it). Timestamps are
  read in the NTP era nearest the local clock, so 2036 is crossed.
  There is no slewing (`adjtime`), so `-B` is refused. `/etc/rc.d/ntpdate`
  runs it once at boot, after the network and dnscache, for the servers
  in `ntpdate_hosts` (none by default).

**Tests.** `tztest` compares localtime, mktime and gmtime for 16 times
in 18 `TZ` values (12 compiled zones, chosen for odd histories: Lord
Howe's half-hour DST, Dublin's negative DST, Casablanca, Troll, Apia's
skipped day) with what the host's glibc gives (`usr/tests/tztest-expect.h`,
made by `tztest -p` on the host), and checks Belka's own handling: the
fallbacks to UTC, `:` and absolute names, all-year DST, a `TZ` changed
without `tzset`, a zone file replaced, `strftime`, and a year of New
York's hours both ways. `ntptest` checks `clock_settime`'s errors and a
step there and back, then runs ntpdate against an SNTP server of its
own on 127.0.0.1: asking, stepping forward and back, a server in 2040,
and refusing a kiss-o'-death, an unsynchronized server, a wrong cookie,
silence and nobody. The RTC self-test sets the RTC a year ahead, reads
it back, and puts it back.

## The audio interface: devices, audiod and ports (decided 2026-12-17)

**Direction**, filling in [the 2026-11-29 decision](#audio-dmedias-ports-and-sndios-server-decided-2026-11-29)
(the boot-tone drivers' notes left the public interface open):

- **The kernel's devices,** `/dev/audio/N` (`<sys/audioio.h>`), one
  per playback device (HDA, AC'97, USB Audio 1). One open at a time
  (EBUSY otherwise), the superuser's or the device node owner's. Its
  ioctls give the device's native formats, rates and channels; set one
  of them with the ring's size and period; start and stop; give the
  position (a 64-bit frame count and the `gethrtime` it was reached);
  and get and set the hardware's output level and mute. The ring is
  mapped with `mmap` through a devmap, taken back at close or unplug.
  `poll` gives POLLOUT once per period (the drivers' interrupts: HDA's
  stream completion over MSI, AC'97's buffer done, USB's isochronous
  completions refilling packets from the ring) and POLLHUP when the
  device goes. The kernel does no mixing or conversion.
- **The server, audiod,** a system daemon started from rc.d: it opens
  the devices as root and runs as its own user, `_audio`, in one `poll`
  loop. It mixes in 32 bits to a device's native format at 48 kHz, takes
  clients' s16, s32 and f32, mono or stereo, at 44.1 kHz (a fixed-ratio
  polyphase filter) or 48 kHz, applies each stream's volume and sets the
  device's own. It writes a few milliseconds ahead of the device's
  position. A client behind is given silence and a dropout record; the
  others go on.
- **Ports,** Belka's own protocol and library (names of our own, not
  IRIX's): a client connects to `/var/run/audiod.sock` (any local user
  may play) and opens a port, a ring in `/dev/shm` passed over the
  socket (`SCM_RIGHTS`). The ring's header holds the client's write
  index, the server's read index, (frame, time) pairs and the dropouts.
  The server sends a message when the fill point is crossed, so a client
  polls its socket. The server checks every index and copies out before
  mixing, so a client can spoil only its own stream.
- **Tools:** `audioplay` (WAV) and `audioctl` (devices, default device,
  volumes).

**First milestone:** playback and volume control, in phases: the kernel
interface on the three drivers (the boot tone rebuilt on it); audiod;
ports and the library; tools and tests (`make test-audio` capturing
two clients mixed, a 44.1 kHz client, a halved volume, and a stalled
client's dropout while the other plays on). **Later:** recording (to
be limited to an `audio` group), and HDMI audio, which needs skld to
pass the monitor's ELD to the HDA driver.

## Audio devices: /dev/audio, and the drivers on interrupts (2026-12-17)

The first phase of [the audio interface](#the-audio-interface-devices-audiod-and-ports-decided-2026-12-17):
the kernel's side. The boot-tone drivers of 2026-12-02 polled one
fixed buffer; each now plays a ring for an owner, on interrupts.

- **The core** (`dev/audio/audio.c`) keeps the units (up to 8; the
  lowest free unit goes to the next device, as `/dev/input`'s do) and
  each device's ring: 128 KB, contiguous and below 4 GB, allocated at
  attach and kept while the device is registered. It is cleared at each
  open and each `AUDIO_SETPARAMS`, so nothing of an owner's is left to
  the next. The position is the bytes the device has taken, kept from
  the driver's ring offset: each reading adds the distance from the
  last, which a period's interrupt bounds. Drivers give a delay (frames
  taken, not yet heard): HDA's FIFO size, USB's queued packets.
- **The device file.** devfs's `/dev/audio/N` (major 24), root's, mode
  0600. As with `/dev/input`, an open makes a private vnode holding the
  device's one open; its last reference closes the device: stopped, the
  devmap revoked (a touch of the old mapping is then a fault) and
  released. `read` and `write` are EINVAL: the ring is mapped.
- **HDA:** the first output stream with a descriptor per period, each
  raising an interrupt (MSI, else INTx). The position is LPIB. The
  output level is the out amplifier nearest the converter on the route
  that has steps (its step size and 0 dB offset from its capabilities).
- **AC'97:** the 32 descriptors cycle whatever the ring's period count.
  When one has played, its interrupt points it at the period it plays
  32 descriptors on, and the last valid index stays one behind the
  current. The position is the current index's period plus what the
  current buffer has played (PICB). The output level is the codec's
  master volume, in 1.5 dB steps; five or six bits, found by writing.
- **USB Audio 1:** xHCI's one-shot isochronous batch became a stream
  (`usb_iso_start`): it keeps 8 packets of 1 ms queued and asks the
  class driver to fill each again as it completes. uaudio copies the
  ring into the packets, so its periods are whole packets (48 frames).
  It registers an audio device when the interface is found (no longer
  only on a test boot) and unregisters it at unplug: the unit is freed,
  an open is stopped and given POLLHUP, and the softc goes at the last
  close. A stream's close and the controller's detach wait for a fill
  in progress (`i_calls`). uaudio's start and stop hold the device
  (`usb_enter`, counted with the pipe callbacks), and the detach frees
  the stream only once no hold or callback remains, so an unplug during
  a close cannot free it under the close.
  No output level yet: that needs the control interface's feature unit.

**Tests.** The boot tone (`make test-audio`) now plays through the
owner's calls on each device: a quarter-second tone through an 80 ms
ring, written ahead of the position as periods end. It checks that the
position never goes back, that the interrupts kept pace with it, that
the rate is about real time, that a stop stops it, the errors (a second
open, one period, starting unset or twice), and the output level's
limits. The WAV captures are checked as before. `pcmtest`
(test-boot, on a QEMU HDA playing to nothing) does the same from user
mode: the node and its permission, EBUSY, the format and ring checks,
the ring mapped and played with poll waking about once a period, the
stop, the output level, and a child's mapping faulting once its open
ends. The device self-test (`make test`) plays QEMU's usb-audio, on a
hub, and has QEMU unplug it (`QEMU_MONITOR`, after the mouse): the open
sees POLLHUP and ENODEV, the unit is free, and the close frees the
rest.

## audiod: the server, its protocol, and its mix (2026-12-17)

The second phase of [the audio interface](#the-audio-interface-devices-audiod-and-ports-decided-2026-12-17):

- **The protocol** (`usr/lib/libaport/aport_proto.h`), libdisplay's
  framing again: a header and a body on a local stream socket, a
  sequence number echoed with an errno value, events with sequence 0,
  and a descriptor riding with a reply. A connection says `AP_HELLO`,
  then may open one port and start, stop, drain and flush it, set its
  level, list the devices, choose one and set their levels. libaport
  is for now only the messages (`ap_msg.c`), which audiod and its test
  share; the clients' library is the next phase.
- **A port's ring** is a `/dev/shm` object, unlinked at once and passed
  with `AP_OPEN`'s reply: a 128-byte header (the client's write index
  and fill point, and on a cache line of their own the server's read
  index, dropout count and a (frame, time) pair under a sequence
  count), then the frames. The indexes are 64-bit frame counts, so
  neither wraps. The server keeps its own read index and never reads
  its fields back, checks the client's at each use (one past the ring
  is read as nothing there: a dropout), and decodes the frames out
  before it mixes. The client cannot shrink the object under it: tmpfs
  refuses to cut a file that is mapped (ETXTBSY), so no guard against
  SIGBUS is needed.
- **Wakes**: while a port plays, the server sends `AP_EV_WAKE` when the
  fillable frames reach the fill point, then not again until the client
  has written (its write index moved). A client that writes in small
  pieces is woken again; one that does nothing is not woken twice.
- **Dropouts**: a playing port short of frames is given silence for
  the rest of the chunk, counted in its ring, and told once per run
  (`AP_EV_DROPOUT`, with where and when it began). Draining runs the
  ring dry without a dropout, then stops and says `AP_EV_DRAINED`.
- **The device**: audiod opens it when a port starts and closes it once
  none has played for two seconds, so pcmtest and other programs may
  have it meanwhile. It asks for 32-bit samples if the device has
  them, 4 periods of 10 ms, and keeps the whole ring mixed ahead of
  the position (`GETPOS` at each period), 40 ms. If it is late past
  the position it skips ahead. An unplugged device is closed and the
  next tried, then each second while ports play. A device chosen with
  `AP_SETDEVICE` is taken at once if one plays.
- **Privilege**: started as root, audiod forks a helper that stays
  root and only opens `/dev/audio/N` for it (`N` checked, the
  descriptor passed back), then becomes `_audio` (uid and gid 70). The
  socket is mode 0666: any local user may play and set levels, as on a
  workstation.
- **Levels**: a port's, as a gain in the mix (0 dB at most). A
  device's: on its hardware if it has a control (clamped to its range,
  applied at each open, and kept per unit until another device takes
  the unit), else in the mix, from -96 dB.
- **The mix** is float, stereo, at 48 kHz. 44.1 kHz ports go through a
  polyphase filter: 160 phases of 48 taps from a Kaiser-windowed sinc
  (β 6.76) cut at 20 kHz, each phase scaled to pass DC whole. mixtest
  measures a 1 kHz tone through it within 0.001 dB, with what is left
  85 dB below, and 15 kHz 89 dB below. Clipping is only on the way
  out, rounding to the device's samples.
- **Clients that misbehave** are put off: a body longer than any
  request's, a reply or event the socket will not take whole (sends
  never wait), or descriptors sent to the server (closed unread).
- **Tests** (`make test-boot`, on QEMU's HDA, with audiod started by
  rc.d): mixtest; and audiodtest, which covers:
  - the requests' checks;
  - a 48 kHz port at its rate and woken at its fill point, the device
    busy to others while it plays;
  - a 44.1 kHz mono float port beside it;
  - two dropouts on a starved port while the other plays on;
  - stop, flush and drain;
  - the device's choice and levels;
  - a write index far past the ring, a refused truncation, an
    oversized body, and a client that goes mid-play;
  - another user's port;
  - the device let go once nothing plays.
- **Left**: a device plugged in while another plays is not taken up
  until that one closes or is chosen. There is no saved level across
  restarts; audioctl, in the tools phase, will set them at boot.

## libaport: the clients' library (2026-12-17)

The third phase of [the audio interface](#the-audio-interface-devices-audiod-and-ports-decided-2026-12-17),
`usr/lib/libaport/aport.h`, a static library as libdisplay is:

- **One handle, `struct aport`, for a connection,** which may open one
  port, as the server allows; a program that only lists devices or
  sets levels (audioctl) uses it without a port. `ap_connect(NULL)`
  takes `$AUDIOD_SOCKET`, else `/var/run/audiod.sock`, and says
  `AP_HELLO` itself.
- **Two ways to play.** `ap_play` writes all it is given, starting the
  port once the ring is full and waiting for wakes as it plays; then
  `ap_drain` waits for the last frame. A program with its own poll
  loop polls `ap_fd`, takes what came with `ap_event`, and writes
  what `ap_fillable` allows with `ap_write`.
- **Events** that come while a request waits for its reply are kept, in
  order, for `ap_event`: 16 of them, the oldest dropped past that, and
  a wake not kept twice. `ap_drain` drops an earlier drain's event.
- **The position** (`ap_position`) is read from the ring under its
  sequence count; EAGAIN until the server has published one.
- **Errors** are -1 with errno: the server's error, or EPIPE once it
  has gone (a reply out of step is taken as gone too). The ring stays
  mapped until `ap_close`, so writes after the server goes are
  harmless.
- **The test**, aporttest (test-boot), uses only the library:
  - a second of tone through `ap_play` takes about a second, its
    position moving at the clock's rate, and drains to its last frame;
  - the poll loop's wakes, at the fill point;
  - a dropout seen as an event, then stop and flush;
  - the devices and their mute;
  - the errors;
  - a server of its own, on a private socket, killed under a
    connection.

## audioplay, audioctl, and the mix heard (2026-12-17)

The last phase of [the audio interface](#the-audio-interface-devices-audiod-and-ports-decided-2026-12-17)'s
first milestone:

- **audioplay** (`usr/bin/audioplay`) plays WAV files, or the standard
  input, through libaport's `ap_play` and `ap_drain`, a connection per
  file. It reads integer samples of 8, 16, 24 and 32 bits and floats of
  32 and 64, mono or stereo, at 44.1 or 48 kHz, and gives the server
  the nearest format it takes: 8 bits widened to s16, 24 to s32, 64
  narrowed to f32. Extensible headers are read by their subformat, and
  a data size of 0 or ~0 (a stream) is read to the end. `-l` plays at a
  level; `-v` says the format, and at the end the frames played and
  dropped. A ring of 200 ms.
- **audioctl** (`usr/bin/audioctl`) lists the devices, chooses the one
  played on (`-d`), and sets a device's level (`-l`, clamped by the
  server) and mute (`-m`, `-M`). It acts on the device playing, else
  the first, unless `-u` names one. Any local user may, as audiod
  allows; nothing keeps the levels across a restart yet.
- **The capture test is in test-boot, not test-audio** as the plan
  had it: audiod needs the system booted, which test-audio's kernel
  alone is not. test-boot's HDA now writes `test-boot.wav` (it was
  `-audiodev none`). The scene `usr/tests/mixscene.sh` plays into it
  with audioplay, from tones usr/tests/wavgen writes:
  1. A 3 kHz marker at half scale.
  2. 500 Hz at 48 kHz together with 1250 Hz from a 44.1 kHz mono
     float file at -6.02 dB.
  3. 700 Hz for 5 s, beside 900 Hz whose player is stopped (SIGSTOP)
     for a second.

  tools/check-mix.c, on the host, cuts the capture into 20 ms windows,
  in which each tone is a whole number of cycles so a DFT bin gives
  its amplitude alone. It finds the marker, then measures:
  - 500 Hz at half the marker and 1250 Hz at a quarter, each within
    1 dB, and 6.02 dB apart within 0.5 dB;
  - everything besides the two tones at least 40 dB down, and nothing
    clipped;
  - 700 Hz within 1 dB of its level in every window for 4.5 s;
  - 900 Hz present, then out for at least 0.4 s, then back.

  Measured: -6.02 and -12.04 dB of the marker, the rest 106 dB down,
  and 900 Hz out for 0.82 s (the second stopped, less the ring it had
  written) while 700 Hz played on. The levels come out exact because
  the path is transparent: the marker is -6.0 dB of full scale, as
  written.
- **utiltest** also covers:
  - audioplay with each format it converts (`-v`'s count, no
    dropouts), including the standard input;
  - its refusals (rate, channels, not a WAV file, a level above 0);
  - audioctl's list, choice, mute and errors;
  - the three audio pages under `mandoc -Tlint`.

## ISO 9660 and Rock Ridge mounts (2026-12-17)

The `iso9660` VFS mounts a block device read-only through the standard
mount syscall. The primary volume descriptor supplies the root and
logical block size. Volume descriptors and directory-record boundaries
use ISO logical sectors. Buffered I/O converts byte offsets to the
device's sector size independently of either ISO unit.

The root System Use field identifies Rock Ridge through SUSP SP and ER.
The reader assembles NM and SL fragments, follows bounded CE
continuations, parses PX and TF, and resolves deep directory relocation
through CL and PL while hiding RE placeholders. Set-ID bits from the
disc are cleared. Special-file entries remain uninstantiated.

Directories use their data offset as vnode identity. Other entries use
the Rock Ridge file serial when available, or the directory record's
offset. Immutable file data fills the normal vnode page cache and
supports private mappings. The mount mutex protects vnode identity and
does not cover directory reads or file I/O.

The initial media profile uses one primary ISO volume and contiguous
file extents. [Supported formats and mount examples](../iso9660.md)

## sysinstall and packages: the base in filesets, xbps for /opt (decided 2026-12-17)

**Direction**, filling in [the file system hierarchy](#the-file-system-hierarchy-2026-11-23)'s
"the manifest ... and the package manager are to come". Its split
stands: the base is installed and updated whole by its own tool, never
by the package manager, and the package manager owns `/opt`,
`/etc/opt` and `/var/opt` and nothing else. Neither SVR4 packaging nor
IPS.

- **sysinstall**, the base's tool, installs, updates and removes
  *filesets*: named sets of files, each an archive with a manifest
  (every file's path, hash, mode and owner) under a signed release.
  ```
  sysinstall -u world                  update the base system
  sysinstall -i ukiyoe                 add a fileset not installed
  sysinstall -d personality_unixware   remove one
  ```
  The manifests are the manifest the hierarchy promised, so verifying
  the base against them, and listing what is installed, come with it.
  Removing a fileset takes exactly what its manifest lists, and is
  refused while another installed fileset needs it.
- **The filesets:**
  - `world`: the base userland tools, mlibc and the other core
    software, released and updated as one version.
  - `kernel` and `compiler` (the toolchain) are filesets of their own.
  - Everything else is a fileset of its own, outside world: Ukiyo-e,
    an X server, a web server, games, and personalities such as
    `personality_unixware`.
- **Updates are applied at the next boot.** `sysinstall -u` and `-i`
  fetch, check and stage the files; `-d` stages the removal. The
  change is made at the next boot, early, before the system's
  services start, by sysinstall itself, a static program in `/sbin`
  so that it runs whatever state the shared libraries are in. Nothing
  in use is replaced under a running system.
- **Staging** is `/var/adm/staging`, under the base's administrative
  state, on the root file system, so the apply is renames.
- **The previous world is kept** by default, to roll back to.
- **Configuration:** a fileset writes `/etc/defaults`, and in `/etc`
  only files that do not exist yet. A changed `/etc` file is never
  overwritten; rc.conf already reads the defaults first and the
  administrator's file over them.
- **Trust:** each release's manifest is signed with ed25519 (in the
  manner of signify), and every file is checked against its hash. So
  releases may come over plain HTTP or from a local disk, and the
  base needs no TLS to update itself.
- **Packages for outside software: xbps**, BSD-licensed, changed to
  Belka's paths:
  - It installs under the one `/opt` prefix (`/opt/bin`, `/opt/lib`,
    ...). Packages are built with that prefix and RUNPATH `/opt/lib`.
  - Its database, keys and cache go to `/var/opt/xbps`, not
    `/var/db/xbps` and `/var/cache/xbps`: `/var/db` is the base's.
  - Its configuration goes to `/etc/opt/xbps.d`.
  - Its repository signatures move from RSA through OpenSSL to
    ed25519, the same verifier as sysinstall's
    ([the plan](#xbps-signed-with-ed25519-the-plan-decided-2026-12-20)).
  - Installed filesets are made known to it as virtual packages,
    naming the shared libraries each provides, so packages can depend
    on libc or on Ukiyo-e's libraries, and xbps neither thinks them
    missing nor installs what needs a fileset that is not there.
- **Building packages: xbps-src**, Void's builder, for now.

**xbps checked** (its source at b834536, 2026-11-03; BSD 2-clause):
- **No `posix_spawn`**, which would have ended this plan: it runs
  package scripts with `fork` and `execv`, `chroot`ing first for
  another root directory (`lib/external/fexec.c`). Linux's namespaces
  are only in two optional helpers for building, `xbps-uunshare` and
  `xbps-uchroot`, which Belka does without.
- **Its needs:** libarchive 3.3.3 or later and OpenSSL or LibreSSL,
  both found by pkg-config. The RSA signatures (`lib/verifysig.c`,
  `bin/xbps-rindex/sign.c`, `lib/pubkey2fp.c`) are what ed25519
  replaces; hashing (`lib/util_hash.c`) and HTTPS in its libfetch
  (`lib/fetch`, `lib/download.c`) use OpenSSL too. With hashes and TLS
  taken elsewhere or left out, OpenSSL is not needed.

**xbps-src's sandbox:** it runs each build through a script,
`common/chroot-style/NAME.sh`, chosen by `XBPS_CHROOT_CMD`. The four
it has are Linux's or unsafe: `uunshare`, `uchroot` and `bwrap` use
namespaces, and `ethereal` builds on the host itself, which it warns
damages the host. Each mounts the package tree and the cache inside
the build root. bash (with libedit) is a small port; namespaces are
not to be emulated. The two ways were `chroot(2)` with a loopback
mount, or building at first on a Linux host for Belka (cross).

**Decided (2026-12-18): packages are built on Belka, and bind mounts
gate it.** Belka's style for xbps-src is `chroot(2)` with bind mounts
(a loopback file system, as Solaris's lofs, showing a directory again
at another place) putting the package tree and the cache inside the
build root. Bind mounts are a prerequisite: native package building
does not start until the kernel has them. No Linux host builds
Belka's packages.

**Open, to settle when the work starts:**
- The manual pages' fileset: world's, or their own.
- A new kernel is in place only after a boot, so applying one at boot
  needs one more reboot into it, made by sysinstall; the previous
  kernel is kept in `/stand` to boot from.
- What survives an apply cut short: a journal of what was done, so
  the next boot finishes or undoes it.
- **Tabled:** per-user installs in `/opt/people/USER`, which do not
  come from xbps for free (a package is built for one prefix).

**Not decided by this:** the order of work. An installer for a fresh
disk would use the same filesets and manifests.

## ISO 9660 Level 3 file sections (2026-12-18)

Follow consecutive directory records of a single file in section order,
including records separated by sector padding. Check the identifier,
flags, and extent bounds before reporting one directory entry. Record
the total length in 64 bits and derive allocated blocks from each
section's length. The first record supplies Rock Ridge metadata.

Lookup builds an immutable array of file and volume offsets for each
multi-extent file. Page fills use the array to find the starting
section and read through any boundary inside the page. Cached Rock
Ridge hard links compare the complete map before sharing vnode identity.
This extends the [initial contiguous-file profile](#iso-9660-and-rock-ridge-mounts-2026-12-17).
[ECMA-119, §7.5 and §10.3](https://ecma-international.org/wp-content/uploads/ECMA-119_5th_edition_december_2024.pdf)

## Local UID history (2026-12-18)

Account administration keeps a root-only `/etc/uid.history` with one
issued UID per line. Image assembly seeds the file from the installed
passwd records. An account operation merges live UIDs before editing
those records, which also seeds an older installation on its first
account update. Deletion and UID changes retain the old UID. Automatic
allocation and explicit UID changes consult the history. The same
account may keep its current UID.

The password-file lock and account transaction cover the history.
A marker records first creation on an older root so rollback restores
the previous absence of the file. Recovery also accepts three-file
journals from the earlier account tools. Preserve the history with
backups and retained file ownership across reinstalls.

## Local GID history (2026-12-19)

Group administration applies the [UID history policy](#local-uid-history-2026-12-18)
to a separate root-only `/etc/gid.history`. Image assembly seeds it from
the installed group list. Account updates merge live groups into the
history before edits. Group deletion and GID changes leave the old GID
reserved for automatic and explicit assignment. A group can keep its
current GID.

Both histories participate in the password-file lock and account
transaction. First-creation markers distinguish independent UID and GID
migration during rollback. Recovery accepts the earlier three-file and
UID-only journals.

## Loopback mounts: lofs (2026-12-19)

The loopback file system shows an existing directory again at another
mount point (a bind mount), after the idea of Solaris's lofs; the code
is Belka's own (`sys/fs/lofs`). It is the prerequisite that
[the package plan](#sysinstall-and-packages-the-base-in-filesets-xbps-for-opt-decided-2026-12-17)
set for building packages on Belka: `chroot(2)` plus loopback mounts
put the package tree and the cache inside xbps-src's build root.

`mount -F lofs [-o ro] /dir /mnt`, or `mount(2)` with type `"lofs"`,
an absolute directory as spec and `MS_RDONLY` for a read-only view.
`chroot(8)` (`usr/sbin/chroot`) is new with it, to run a command in a
tree built of such mounts.

**Model.** Each lofs vnode stands for one vnode underneath, holds it,
and passes every operation to it: lookups, attributes, reads and
writes, directory reads, links and renames, fsync, poll, ioctl, and
`VOP_GETPAGE`/`VOP_PUTPAGE`. The directory may be in any file system and
the mount point in any other. A directory that is itself in a loopback
mount is shown by what it stands for (`vn_realvp()`), so lofs never
stacks on lofs, and a read-only view shown again stays read-only.

- **Not recursive.** Lookups below the directory do not cross mount
  points: a directory with a file system mounted on it shows what is
  in it underneath, as Linux's plain bind does (Solaris's lofs shows
  submounts). Every vnode underneath therefore belongs to one file
  system, recorded in the new `vfs_under`. Mounting on top of a
  directory inside a loopback mount works as anywhere.
- **Identity.** At most one lofs vnode per vnode underneath per mount,
  found in a hash under the mount's `lm_lock`. A directory so has one
  identity, which lookup's `cur == root` test needs: a `chroot(2)` into
  or across a loopback mount stops `..` at its root. `..` at a lofs root
  is the root (lookup crosses out to the covered vnode itself). lofs
  vnodes are shared vnodes that `VOP_INACTIVE` tears down
  (`VN_INACTIVE_NOCACHE`): an idle mount holds only its root.
- **Wrapped types.** Directories, regular files and symbolic links.
  Device files, FIFOs and sockets come back unwrapped, so a FIFO or a
  local socket's name meets the same node by either path, and devices
  keep their own vnodes (STREAMS, `vop_map`). The cost: such a node
  opened through a loopback mount does not keep the mount busy, and a
  read-only view does not stop writes to a device, as a read-only file
  system does not.
- **What keys on the file.** Mappings, exec and record locks use the
  vnode underneath: `sys_mmap()` and `elf_map()` map `vn_realvp()`, so
  pages, `v_nmap` (which truncation checks) and address-wait keys are
  the file's; `vfs_reclock.c` keeps locks on it, so locks taken by
  either path conflict. A mapping therefore holds the file and not the
  loopback mount, which can be unmounted under it, as Solaris's does.
- **Names.** The mount is `VFS_NODNLC`: lookup caches no names under lofs
  vnodes. lofs looks names up in the name cache of the directory
  underneath and fills it there, and its remove, rename and rmdir purge
  them there; changes by either path are seen by the other at once.
- **Attributes.** `stat(2)` gives the file's own inode number with the
  loopback mount's device (`vfs_fsid`). mlibc's `getcwd()` compares
  directory entries' inode numbers on the same device and stats entries
  across a device change, so this keeps `pwd -P` right even for a
  directory shown again in its own file system. `statvfs` reports the
  file system underneath, with basetype `lofs`.
- **Read-only.** A read-only mount refuses every change with `EROFS`
  (open for writing, create, remove, link, rename, mkdir, rmdir,
  symlink, setattr, write) and is listed `ro`; the directory can still
  change by its own path.
- **Loops.** The mount point may not be the directory or below it:
  `ELOOP`. The check climbs from the covered vnode through `..` and out
  of mounts to the system root, comparing `vn_realvp()` with the
  directory, and from each lofs vnode on the way also climbs the
  directory it shows. To give it the mount point, `vfs_mount_named()`
  now sets `vfs_vnodecovered` before `VFS_MOUNT`.
- **Unmount.** A loopback mount is busy while any vnode but its root is
  referenced, or the root beyond the mount's own reference. The file
  system underneath refuses to unmount (`EBUSY`) while a loopback mount
  shows it (`vfs_under`, checked in `vfs_unmount()`), rather than
  leaving binds to a vanished tree; unmount the loopback mounts first.
  `umount -a` already goes newest first.
- **Mount table.** A lofs mount lists its directory as special, longer
  than `VFS_SPECSZ` allows, so `struct vfs` gained `vfs_resource`, which
  the mount table prints in place of `vfs_special`; its line buffer is
  now allocated rather than on the stack.

**Known limits.** A directory renamed out of the shown subtree by its
own path keeps its lofs vnode, and `..` from it climbs the tree
underneath rather than the view, as a plain `chroot(2)` can be escaped
the same way. Linking or renaming between the view and the directory's
own path is `EXDEV`, as between any two mounts.

Tested by `selftest_vfs` (`test_lofs`: tmpfs shown in tmpfs and across
two tmpfs mounts, identity, the name cache both ways, read-only, loops,
busy and clean unmounts, mounts inside a view, FIFOs), by `boottest`
(`test_lofs_map`: a shared writable mapping through a view), and by
`utiltest.sh` (an ext2 directory shown in tmpfs, read-only views, and a
chroot of read-only views of `/usr/bin` and `/usr/lib64` that runs
dynamic programs, mapping `ld.so.1` and `libc.so.1` through lofs).

## bindroot: xbps-src's sandbox, over lofs (2026-12-19)

Follows [packages](#sysinstall-and-packages-the-base-in-filesets-xbps-for-opt-decided-2026-12-17)'
"chroot(2) with bind mounts" and [lofs](#loopback-mounts-lofs-2026-12-19).
xbps-src runs every build through `common/chroot-style/NAME.sh
MASTERDIR DISTDIR HOSTDIR EXTRA_ARGS COMMAND...`, which must show the
package tree at `/void-packages`, the cache at `/host` and each `-b
FROM:TO`, and run the command chrooted. Void's styles do that with
Linux namespaces or bubblewrap. Belka's mount(2) and chroot(2) are the
superuser's, and xbps-src refuses to run as root, so a privileged
helper is needed, as Void's `xbps-uchroot` is.

**Decided: `bindroot(8)`, set-user-ID root, mode 4750, group `build`
(gid 80).** `bindroot [-b src:dst] [-r src:dst] [-d dir] root command`
runs command as the caller in root with the directories shown inside;
`bindroot -u root` removes what one left mounted. Its style script is
`/usr/share/xbps-src/chroot-style/belka.sh` (in the tree at
`usr/share/xbps-src`), for the void-packages fork to link: the tree
read-only at `/void-packages`, HOSTDIR read-write at `/host`, `/dev` and
`/proc` read-only (devices and processes still work through them),
`-b` read-write. No `/sys` (Belka has none), and `/tmp` is the
masterdir's own. xbps-src's temporary masterdirs (`-t`, overlayfs) are
not offered.

Membership of `build` is meant to give nothing beyond the member's own
rights:

- **Every directory is opened as the caller and mounted by its
  descriptor.** mount(2) takes a `struct lofs_mount_data` (version and
  descriptor; spec still names it, absolute, for the mount table), so
  only what the caller can read can be shown, and a path changed
  between the check and the mount changes nothing.
- **Nothing is mounted on a path the caller controls.** root is shown
  at `/var/run/bindroot/UID.PID` (a directory of root's, on tmpfs), and
  bindroot chroots into that view before mounting the rest, so their
  mount points are looked up inside the view: a symbolic link there
  (`/evil -> /etc`) resolves inside, and a mount on a lofs vnode covers
  only the view. A side effect xbps-src wants: no mount is ever inside
  the masterdir, so `rm -rf` of it cannot cross into the host's cache,
  whatever state a build was left in.
- **Every mount is nosuid.** A host set-user-ID program shown in the
  root (`su`, through the `/usr/bin` view), or a hard link to one in
  the caller's tree, would otherwise read the caller's `/etc/passwd` as
  root's. The root itself is a nosuid view, which covers the hard
  links.
- **The command runs with the caller's real, effective and saved ids**
  (checked: setuid(0) must then fail) and none of bindroot's
  descriptors (all close-on-exec; the system root's descriptor, which
  would let it out, especially). bindroot itself becomes root through
  and through before it mounts, so the caller can neither trace nor
  signal it; it ignores SIGINT and SIGQUIT (the terminal sends them to
  the command too), passes on SIGHUP and SIGTERM, waits, and unmounts,
  newest first, retrying a busy mount for ten seconds. What stays busy
  (a process left running inside) is reported and left; `bindroot -u`
  removes the caller's views of that root whose bindroot has exited.

**Kernel changes this needed:**

- **`MS_NOSUID`** (was refused): `VFS_NOSUID` on the mount, shown as
  `,nosuid` in the mount table's options; exec ignores `S_ISUID` and
  `S_ISGID` of a file found on such a mount, judged by the vnode the
  path found (so a lofs view's flag counts, not only the real file
  system's). A lofs view of a nosuid file system or view is nosuid.
  `mount -o nosuid` and `suid`; `mount`'s listing adds `/nosuid`.
- **lofs by descriptor**, above (`LOFS_MOUNT_VERSION` 1; in the ABI
  check).
- **Mount points made in a chroot are recorded from the system root.**
  The mount table had the path as given, which inside a chroot names
  the wrong place, and `-u` (or an administrator) unmounts by those
  paths. `vfs_mount_named` now finds the path of the caller's root
  directory, before taking `vfs_mutex`, by climbing `..` (and from a
  mounted root to what it covers) to `rootdir` and finding each
  directory's name in its parent by `VOP_READDIR`, inode number first,
  then a lookup to the same vnode; that path goes in front. If the root
  cannot be placed (removed, or deeper than `MAXPATHLEN`), the path is
  recorded as given. Only mounts made inside a chroot pay for the walk.
  `vfs_mount_named` also takes the `VFS_NOSUID` flag.

No new locks: the walk holds a reference at each step and reads
`p_rdir` under `p_lock`, as lookup does.

**Known limits:**
- A build can still use everything the caller can reach through what
  is shown, and the network; bindroot is a tree of its own, not a jail
  (Belka has no network namespaces or resource limits per tree).
- `/dev` is the system's, read-only as a directory: a build can open
  any device the caller may.
- Views left by a bindroot killed by the superuser stay until `-u` or
  a reboot (`/var/run` is tmpfs).

**Tests:** the VFS self-test checks `VFS_NOSUID` asked for and kept by a
view of the view. utiltest, as the test user (in `build`) and test2
(not): the mode and group; test2 refused; the command's ids; a
set-user-ID root copy of `id` in the root running as root outside and
as the caller inside; a read-only source; writes to a read-write bind
and to the root; a mount point through `/evil -> /etc` landing inside;
an unreadable source and a `..` refused; exit statuses 3 and 127; the
mount table while one runs (paths from the system root, `nosuid`);
nothing left after; a mount left busy by a background process, `-u`
refused while it is busy and clean after; and belka.sh with a package
tree, a cache, an extra bind, `/dev/null` and a process file in `/proc`.

## getopt(1), and xbps-src's shell surveyed (2026-12-20)

**getopt(1): Belka's own, System V's command, quoting its output.**
xbps-src needs the command once, with short options only, to let
options follow the build target:

    eval set -- $(getopt "$XBPS_OPTSTRING" "$@");

after which `getopts` does the parsing. util-linux's getopt is GPL,
and POSIX specifies only `getopts` and `getopt()`, so Belka has its own,
fresh (`usr/bin/getopt`): `getopt optstring [argument ...]` writes the
options first (each in a word, an argument in the next), then `--`,
then the operands; options after operands are moved before them unless
optstring starts with `+`. Unlike System V's, every argument and operand
is single-quoted, so `eval` gives back words with blanks and quotes in
them. Unknown options and missing arguments are reported and left out
(status 1); no long options (`-o`, `-l`), which nothing needs yet.

**xbps-src under zsh instead of bash: surveyed, then decided.** bash is
GPL-3.0; zsh's licence is permissive (its GPL shell functions, named in
their headers, would be left out). zsh's `emulate ksh` (KSH_ARRAYS,
SH_WORD_SPLIT, GLOB_SUBST, KSH_GLOB) with BASH_REMATCH and
BSD_ECHO set covers most of bash's syntax. A static scan of
void-packages (f891dcc7, 2026-12-20: 9727 templates, 13594 lines of
xbps-src and `common/`) for what that leaves out:

| What | Templates | xbps-src and common/ |
|---|---|---|
| `${v,,}` `${v^^}` (case change; zsh `${(L)v}`) | 6 (23 lines) | 2 (3 lines) |
| `${!v}`, `${!prefix@}`, `${!a[@]}` (zsh `${(P)v}`, `${(k)a}`) | 0 | 6 (15 lines) |
| `${v@Q}` (zsh `${(q)v}`) | 2 (firefox, firefox-esr) | 0 |
| `set -E` | 0 | 1 |
| `compgen -G` (build-style/tree-sitter) | 0 | 1 (3 lines) |
| `shopt`, `mapfile`, `read -a`, `BASH_SOURCE`, `FUNCNAME` (a prelude of functions can supply) | 3 | 4 |
| namerefs, `declare -F`, `type -t`, `PIPESTATUS`, `export -f`, `wait -n`, `[[ -v` | 0 | 0 |

**The larger finding: the build root's bash is not only xbps-src's.**
Void's `base-chroot` installs `chroot-bash`, which also makes
`/usr/bin/sh` bash, so every package is built with bash as `sh`, and
upstream build scripts written for `#!/bin/bash` (invisible to a scan of
templates; 31 templates call bash or name `/bin/bash` themselves, Go's
`make.bash` among them) have always found it. Running xbps-src under zsh
removes bash from xbps-src, not from what the packages' own build
systems may want. Belka's `/bin/sh` is mksh, nearer bash than dash is,
which helps with `sh` scripts but not with `#!/bin/bash` ones.

**The live run (same day): zsh agrees with bash on every template.**
zsh 5.9, built on the Linux host, ran xbps-src itself through a prelude
(`emulate ksh`, then KSH_ARRAYS, SH_WORD_SPLIT, BASH_REMATCH, BSD_ECHO,
NO_NOMATCH, OCTAL_ZEROES, NO_LOCAL_OPTIONS, NO_LOCAL_TRAPS; functions for
`shopt`, `mapfile`, `read -a`, and bash's quiet `unset`), with stand-ins
for the xbps binaries, and its output was compared with bash's on an
untouched tree, three ways:

| Pass | Names | Same as bash |
|---|---|---|
| `show` (the template's fields) | 9727 source packages | all |
| `show-pkg-var-dump` (runs subpackage bodies) | 15166, subpackages too | all |
| `show -p` 36 more variables (dependencies, flags, build arguments) | 9727 | all |

(sddm's one difference is the tree's own path, which differs by design.)
Getting there took about 200 changed lines in 43 files
(`~/devel/upstream/xbps-zsh-survey/`, with the prelude and the drivers):

- the scan's list: case changes, `${!v}` and `${!prefix@}`;
- what the scan missed: regexes with bare parentheses after `[[ =~`
  (2 lines; zsh will not parse the file), `export X+=value` (86 template
  lines and 3 shared files; becomes `export X; X+=value`), quotes in a
  pattern inside double quotes (`"${v/'usr/'}"`, root's template and
  `show.sh`; silently different), and `typeset -F` (xbps-src's way of
  finding subpackages: a reserved word in zsh, where it lists floats, so
  every subpackage found that way was lost; becomes `${(ko)functions[@]}`
  with `LC_ALL=C` for bash's order);
- for the build steps, not reached by `show`: `run_func`'s `set -E` and
  `trap -p ERR` (zsh has neither; an ERR trap already fires in functions,
  and the toy version stops on a nested failure as bash does, but
  reports line 0), the fetch hook's three `${!array[@]}`, and
  tree-sitter's `compgen -G`.

All 179 shared scripts (build styles, hooks, helpers, xbps-src's build
steps) parse under the prelude. What `show` does not reach is execution
of `do_*` and `pre_`/`post_` functions and hooks: that needs real builds.
Building zsh 5.9 with GCC 14 needs its configure run with implicit
declarations as warnings (`-std=gnu99` and `-Wno-error=...`): otherwise
its sigsuspend, kill and link probes fail quietly and every `$(...)`
hangs. Belka's zsh port will need the same.

**Decided (2026-12-20): zsh only; no bash, in the build root or
anywhere.** Belka stays free of GPL shells. xbps-src runs under zsh in
Belka's fork of void-packages, with the prelude and edits above; the
fork's `#!/bin/bash` lines (xbps-src and its build-step scripts) name
zsh through a wrapper that loads the prelude. In the build root `sh` is
mksh, as on the rest of Belka. A package whose own build wants bash
(`#!/bin/bash`, `bash` in `hostmakedepends`, Go's `make.bash`) is
patched in the fork to run under mksh or zsh, or is not built; real
builds will say how many there are. Next for this: a zsh port
(`contrib/zsh`, the release tarball without its GPL functions, built
with the configure flags above), then pkgconf, libarchive and xbps.

## zsh 5.9: imported, built without its configure (2026-12-20)

xbps-src's shell, after the decision above. Its last paragraph expected
zsh's configure with the GCC 14 flags; instead zsh is built the way mksh
and tcsh are, which keeps downloaded scripts out of the build:

- **Import** (`contrib/zsh`, unchanged release files; `README.belka`
  lists them): the C sources and module descriptions, the function
  library, the Base, Unix, Zsh, BSD, Solaris and X completions, the
  manual pages. Left out: the four GPL completions, other systems'
  completions, the modules Belka cannot back (attr, cap, curses,
  gdbm, pcre, example) and the whole build system.
- **Configuration by hand** (`usr/lib/compat/zsh/config.h`): the
  HAVE_ settings were checked one by one against mlibc's headers and
  libc.a, libcompat and libterminfo. Belka-specific: utmpx without
  utmp; `RLIMIT_AS` an alias of `RLIMIT_VMEM` (`RLIMIT_VMEM_IS_AS`);
  NetBSD's `<term.h>`, which zsh includes only beside a curses header,
  so `zshcurses.h` is empty; no `prctl` (mlibc has the call but not
  `PR_SET_NAME`); `SYNCH` for zftp, which mlibc's `<arpa/telnet.h>`
  lacks; and `wait3()` mapped to `wait4(-1, ...)`, since mlibc's
  `wait3` is a stub that complains (tcsh met the same).
- **Generators of Belka's own** in place of zsh's: `zsh-makepro.awk`
  (prototypes, written `name _((args))` as zsh's are, so that macros
  named like functions do not expand in them), `zsh-modules.awk` (the
  `.mdh` headers, `bltinmods.list`, `zshxmods.h` from the `.mdd`
  files), `zsh-signames.sh` (signal and errno tables, read from
  mlibc's headers in their order with `cpp -dD`), `zsh-widgets.awk`
  (zle's tables). The module glue and zle tables match what zsh's own
  scripts made on the Linux host, less its dynamic-module comments.
- **One program**: every module is linked in (no `DYNAMIC`), the
  shell's default set autoloaded as upstream's. Functions are flat in
  `/usr/share/zsh/5.9/functions`; no global startup files are
  installed (`/etc/zsh/*` if wanted).
- **mlibc**: `sysconf(_SC_CHILD_MAX)` now answers -1 (indeterminate:
  Belka has no per-user process limit) instead of the generic code's
  25 with a warning on stderr, which zsh's first background job
  printed.

`utiltest` checks the shell (substitution, pipelines, jobs, traps,
signal names), the modules xbps-src's prelude leans on (parameter for
`$functions`, regex and `BASH_REMATCH`, `emulate ksh` with
KSH_ARRAYS), getopt with `eval`, zstat, ulimit, datetime, terminfo,
compinit over the function library, and the manual page.

## pkgconf 2.5.1 as pkg-config (2026-12-20)

The freedesktop pkg-config is GPL, so Belka's is pkgconf (ISC), which
reads the same `.pc` files and takes the same options. 2.5.1 is the
last 2.x release; 3.0 is left for later.

- **Imported** (`contrib/pkgconf`): libpkgconf, the `pkgconf` program
  and three manual pages, unchanged. Left out: its meson and autotools
  builds, Windows files, bomtool, its kyua test suite, and `pkg.m4`
  (GPL with the autoconf exception, and the base has no aclocal; the
  build root can carry it later if a package regenerates `configure`).
- **Built** by `mk/userland.mk` from a hand-written `config.h`
  (`usr/lib/compat/pkgconf/libpkgconf/config.h`): mlibc has strlcpy,
  strlcat, strndup and reallocarray, so pkgconf's stand-ins compile
  to nothing. libpkgconf is linked into the program (no shared
  library: nothing else in the base uses it).
- **Installed** as `/usr/bin/pkgconf`, with `pkg-config` a hard link
  (and `pkg-config.1` beside `pkgconf.1`), so autoconf, meson and
  xbps's configure find it by either name.
- **Search path**: `/opt/lib/pkgconfig:/opt/share/pkgconfig`, then
  `/usr/lib64/pkgconfig:/usr/share/pkgconfig`: packages first, as
  their libraries are found by RUNPATH before the base's. Personality
  files likewise under `/opt/share` and `/usr/share`. `/usr/lib64` and
  `/usr/include` are the system directories pkgconf leaves out of
  `--libs` and `--cflags`.
- **Open**: whether the base filesets ship `.pc` files of their own
  (libc's, Ukiyo-e's, terminfo's) for packages to name; and, for
  cross builds in xbps-src, a personality file for Belka's triplet.

## MB_CUR_MAX follows the locale; NetBSD regex bytes unsigned (2026-12-20)

`grep -i` crashed on a byte the C locale has no character for (0xA0,
which man printed for a non-breaking space). Two faults met:

- **mlibc's `MB_CUR_MAX` was the constant 4**, even in the C locale,
  whose encoding is a byte to a character. Programs that pick a path
  by it took their multibyte ones: NetBSD's regex its multibyte
  matcher, mandoc its UTF-8 output after it had chosen ASCII for the
  C locale (so U+00A0 went out as the byte 0xA0). It is now the active
  locale's `_NL_CTYPE_MB_CUR_MAX` (1 in C and POSIX, 4 in a UTF-8
  locale's data), through `__mlibc_mb_cur_max()`, as glibc and musl
  do. Nothing may size a static array by it; `MB_LEN_MAX` is for that.
- **NetBSD's regex, built without `NLS`**, read a byte as plain
  `char` in its fallbacks (`xmbrtowc` in regexec.c; `wgetnext` and
  `p_b_coll_elem` in regcomp.c), so 0xA0 became 0xFFFFFFA0 and
  indexed far past a set's bitmap. Read as `unsigned char` now, as its
  own `xmbrtowc_dummy` does; this is still needed in a UTF-8 locale,
  where the multibyte matcher is right. Building it with `NLS` (real
  multibyte regex) is left for when Belka ships UTF-8 locales.

## libarchive 3.8.11 and bsdtar (2026-12-20)

xbps reads and writes its packages with libarchive, and xbps-src
unpacks sources with bsdtar, so both come in now; xbps itself next.

- **Imported** (`contrib/libarchive`, unchanged): the library less its
  Windows files, libarchive_fe, bsdtar and the manual pages. BSD
  2-clause with the exceptions its COPYING lists (UC Regents 3-clause,
  public domain, CC0 for BLAKE2); no GPL file. Left out: configure and
  CMake, bsdcpio, bsdcat, bsdunzip (pax is Belka's tar and cpio), tests.
- **Built** by `mk/libarchive.mk` from a hand-written `config.h`
  (`usr/lib/compat/libarchive/config.h`), its HAVE_ list checked
  against mlibc's headers and libc.a and the compat library.
  `libarchive.a` is static, for xbps to link; bsdtar is linked
  statically with it and zlib.
- **Two fixes in the configuration, not the sources:** cpio's private
  `le32dec`/`be32dec` are renamed past the compat `<sys/endian.h>`;
  `SIGINFO`, which the compat headers make 0 for programs that ignore
  `sigaction`'s refusal, is undefined, as bsdtar stops on the refusal
  (it keeps `SIGUSR1` for progress).
- **Compression: zlib only.** Gzip and zip's deflate are built in.
  bzip2, xz, lz4 and zstd are read and written through their programs,
  which Belka does not have. **Open:** xbps packages default to zstd
  and many source tarballs are `.tar.xz`, so zstd and xz (both with
  permissive licences: BSD for zstd, 0BSD/public domain for xz) are
  the next libraries to port, linked into libarchive; bzip2 after.
- **Not supported:** iconv (names are kept as bytes), ACLs, extended
  attributes, file flags; no crypto library, so archive digests and
  encrypted zip, 7-Zip and RAR are not available. xbps does its own
  hashing.
- **Installed:** `/usr/bin/bsdtar`, its manual page, and tar.5, cpio.5,
  mtree.5 and libarchive-formats.5. The library and headers are not on
  the image: xbps is built in the tree.

## XZ Utils 5.8.5 and Zstandard 1.6.0, into libarchive (2026-12-20)

The open item of the libarchive entry: xbps packages default to zstd
and many source tarballs are `.tar.xz`, so both libraries are built
in and linked into libarchive (and bsdtar), and their programs go on
the image.

- **xz** (`contrib/xz`): liblzma, its tuklib helpers and the xz
  program, all 0BSD. Left out: GNU getopt_long (LGPL; mlibc has
  one), the xzgrep/xzdiff/xzless/xzmore scripts (GPL), xzdec and
  lzmainfo. Every filter, match finder and check, with POSIX threads
  (liblzma's threaded encoder, which libarchive uses).
- **zstd** (`contrib/zstd`): dual-licensed BSD or GPLv2; Belka takes
  the BSD licence and does not import the GPL text. The library and
  the zstd program, with `ZSTD_MULTITHREAD`; no legacy formats, no
  assembly (`ZSTD_DISABLE_ASM`), and its xxHash renamed into `ZSTD_`
  as upstream builds it, so it cannot meet libarchive's.
- **Built** by `mk/xz.mk` and `mk/zstd.mk` (xz from a hand-written
  `usr/lib/compat/xz/config.h`; zstd needs only macros), static
  libraries like libarchive's.
- **Installed:** `/usr/bin/xz` (with unxz, xzcat, lzma, unlzma,
  lzcat) and `/usr/bin/zstd` (with unzstd, zstdcat, zstdmt), their
  manual pages and licences.
- **CPU count and memory:** the kernel offers programs neither yet.
  mlibc's generic `sysconf` answered `_SC_NPROCESSORS_ONLN` with 1
  and a warning on stderr, which zstd asks on every run; Belka's
  sysdeps now say -1 (indeterminate), as they already did for the page
  counts, and both programs take one CPU. `-T0` is thus one thread,
  and xz's memory limits assume 128 MiB. **Open:** a kernel query
  for the online CPUs and physical memory, behind these `sysconf`
  names. **Settled** by sysconfig, below.
- bzip2, lz4 and lzo remain external programs to libarchive, which
  Belka lacks; none is needed for xbps.

## sysconfig: processor and memory counts for sysconf (2026-12-20)

Programs could not learn how many processors run or how much memory
there is: `sysconf` answered -1, so `xz -T0` and `zstd -T0` ran one
thread and xz assumed 128 MiB.

- **Interface:** `sysconfig(name)`, call 137, the number System V
  gave its call of that name, which C libraries used for `sysconf`'s
  values only the kernel knows. One number per call, no buffer, so
  `sysinfo` (call 139, strings) was not stretched to carry numbers.
  The names (`<sys/sysconfig.h>`) and their numbers are Belka's own:
  `_CONFIG_NPROC_CONF`, `_CONFIG_NPROC_ONLN`, `_CONFIG_PHYS_PAGES`,
  `_CONFIG_AVPHYS_PAGES`; an unknown name is `EINVAL`. They are in
  the ABI check, and mlibc's copy of the header is installed.
- **Values:** processors found is the count the boot loader reported,
  up to `MAXCPUS` (`ncpus_conf`), whether or not each started;
  processors running is `ncpus`. Physical pages are the pages under
  the page allocator (`page_managed`), which grows once when the boot
  loader's memory is reclaimed; available pages are those free or
  cached (`page_freemem`), cached pages being given up on demand.
- **mlibc** answers `_SC_NPROCESSORS_CONF`, `_SC_NPROCESSORS_ONLN`,
  `_SC_PHYS_PAGES` and `_SC_AVPHYS_PAGES` from it. xz now takes both
  counts from `sysconf` (`TUKLIB_CPUCORES_SYSCONF`,
  `TUKLIB_PHYSMEM_SYSCONF`); zstd already asked `sysconf`.
- **getconf** (NetBSD's) lists `NPROCESSORS_CONF` and
  `NPROCESSORS_ONLN`, which it kept for `_NETBSD_SOURCE`, and gains
  `PHYS_PAGES` and `AVPHYS_PAGES`; a leading underscore is accepted,
  so `getconf _NPROCESSORS_ONLN` works as scripts expect.
- No processor goes offline after boot, so the running count changes
  only while the secondaries start.
- **xz and zstd as a Unix, not Linux:** the host GCC defines
  `__linux__` and Clang's ELF target names no system, so zstd counted
  processors through its Linux code under GCC and assumed one under
  Clang. Both are now built as dhcpcd is (`__linux__` and kin
  undefined, `__unix__` and `__belka__` defined), and zstd's
  `programs/util.c` takes its POSIX `sysconf` branch on Belka (a
  marked one-line change).

## nproc(1) (2026-12-20)

xbps-src takes its default make jobs from `nproc` and falls back to
one without it. Belka's `usr/bin/nproc` is its own, MIT, written to
the command's documented behaviour: the processors running
(`_SC_NPROCESSORS_ONLN`, from sysconfig); `--all` for those found
(`_SC_NPROCESSORS_CONF`); `--ignore=n` to take some away; never below
1. `OMP_NUM_THREADS` (its first entry) replaces the count and
`OMP_THREAD_LIMIT` caps it, as scripts tuned for OpenMP expect; `--all`
ignores both. Belka has no processor sets or affinity masks, so
nothing narrows the running count. No `--help` or `--version`.

## xbps signed with ed25519: the plan (decided 2026-12-20)

**Direction**, for the xbps part of [sysinstall and
packages](#sysinstall-and-packages-the-base-in-filesets-xbps-for-opt-decided-2026-12-17):
xbps without an SSL library. OpenSSL did three things in it. Signatures
become ed25519 in signify's formats, hashes come from a small library
of the base, and TLS goes.

- **Ed25519 is Monocypher's** (BSD or CC0, one file and a small one
  for SHA-512), not code of our own.
- **Keys and signatures are signify's files**, so a key pair is made,
  and anything xbps or sysinstall checks can be checked by hand, with
  one small known program.
- **The repository's index is signed**, which upstream does not do:
  there, an index is trusted as fetched, and only packages are signed.
  An altered index can hide an update or offer an old, properly signed
  package.
- **Transport is HTTP** (or FTP, or a file): trust is in the
  signatures. `https://` is refused with a message that says so. What
  a network can still see is which packages are fetched.

**Phases:**

1. **libsig and signify** (the next section).
2. **xbps built**: `contrib/xbps` without its configure script and
   without OpenSSL; hashes through libsig, libfetch without TLS;
   `/opt`, `/var/opt/xbps` and `/etc/opt/xbps.d`.
3. **ed25519 in xbps:**
   - `PKG.xbps.sig`, over the whole package. `.sig2` stays the name of
     upstream's RSA signatures, so neither is taken for the other.
   - `ARCH-repodata.sig` over the index, which gains the time it was
     made. A client keeps the newest time it has seen for each
     repository and refuses an index that is older, or not signed.
   - `xbps-rindex --sign` and `--sign-pkg` take a signify secret key.
   - Belka's repository key comes with the base. Another repository's
     is trusted on first use, after a question.
   - **The question shows the public key itself**, its line of base64,
     not the key's number: the number is random and chosen by the
     key's maker, so anyone can make a second key with the same one.
     The number only names the file a trusted key is kept in, and the
     key in that file must be the same key.
   - Tested on a repository over `file://` and HTTP: a changed
     package, a changed index, an old index put back, and an unknown
     key, each refused.
4. **Filesets as virtual packages**, naming their shared libraries, and
   one package built with xbps-src under bindroot and installed.

## libsig and signify (2026-12-20)

`usr/lib/libsig` is a static library for programs that install
software: sysinstall, which is static itself, and xbps.

- **Whole files are signed**, plain Ed25519 over the message as signify
  does, not over a digest of it. A verifier reads the message once, in
  pieces, feeding SHA-512, and gives the result to Monocypher's check
  of the equation (`crypto_eddsa_check_equation`), so the size of a
  package costs no memory. The caller may use nothing it read until
  the verdict, and then must use the same descriptor, not the name.
- **Signing reads the file twice**, since the nonce comes from a hash
  of the message. If the file changed between the two, one nonce would
  serve two messages, and two such signatures give the secret key
  away. The second reading computes the nonce's hash again, and
  nothing is given out unless it agrees.
- **The text of a key or signature is read strictly**: the first
  line's words, one spelling of the base64 (its spare bits clear), and
  nothing after it. Key derivation rounds are capped, so that a hostile
  key file cannot take hours.
- **Randomness** for keys, key numbers and salts is `getentropy`; if it
  fails the program ends. The compat library's `arc4random` is a small
  generator seeded from the clock, good for temporary names only, so
  the OpenBSD sources' `arc4random_buf` is pointed at libsig's.
- **SHA-2 is OpenBSD's** (ISC), not NetBSD's as first meant: signify
  uses its interface, including SHA-512/256 for signed gzip archives,
  which NetBSD's lacks. It comes with bcrypt_pbkdf and Blowfish, for
  keys behind a passphrase, in `contrib/openbsd`. The C versions are
  built; OpenBSD's amd64 assembly is not imported.
- **signify(1)** is OpenBSD's, unchanged, over a small set of
  stand-ins (`usr/lib/compat/openbsd`). It keeps its own reading of the
  formats and does not use libsig's, so the two check each other. It
  reads a message whole into memory, up to 1 GB; libsig does not.
  `pledge` is nothing on Belka.

**Tests** (`usr/tests/pksigtest.c`, `usr/tests/signify.sh`, in
utiltest): RFC 8032's vectors, in memory, from a file and a byte at a
time; FIPS 180's for SHA-2 and OpenBSD's for bcrypt_pbkdf; one bit
changed in the message, the signature or the key; the second spelling
of a signature's scalar; keys cut short or added to. Then signify and
libsig on each other's keys and signatures, with and without a
passphrase, and on a key, a message and a signature made on OpenBSD,
whose signature both reproduce exactly.

## O_NOFOLLOW and O_DIRECTORY in the kernel (2026-12-20)

`open` and `openat` take both flags. Until now mlibc carried them out,
with an `fstatat` before the open and an `fstat` after it, so a name
could be made a symbolic link between the check and the open. xbps
unpacks packages as root through libarchive, which relies on
O_NOFOLLOW not to write through a planted link.

- **The check is on the vnode opened.** `vn_openat` looks the path up
  without following a last link, and asks the type of the vnode the
  lookup gave, which is the one it goes on to open. The name is not
  read twice.
- **Errors.** O_NOFOLLOW on a last symbolic link is `ELOOP`, also with
  O_DIRECTORY; O_DIRECTORY on anything else that is not a directory is
  `ENOTDIR`. Both come before the permission check, truncation and
  `VOP_OPEN`: a FIFO or a device refused is never opened, where the
  library's check came after the open and its effects.
- **Only the last name.** Links earlier in a path are followed. Trailing
  slashes are ignored, as in every lookup, so `link/` is the link.
- **O_CREAT | O_EXCL does not follow a last link** either, as POSIX
  asks: it is `EEXIST`, dangling or not. It used to follow one, and
  make the file a dangling link pointed at. O_CREAT alone still does,
  unless O_NOFOLLOW is given.
- **O_CREAT | O_DIRECTORY is `EINVAL`**, whatever the name is. POSIX
  leaves it unspecified; `open` makes regular files only, and the
  library's version made one and then failed.
- **Values** are the ones mlibc had, from later System V: 0x20000 and
  0x1000000. The flags are not kept in the open file, so `F_GETFL` does
  not show them.
- **O_CLOEXEC is still the library's**, set with `fcntl` after the open:
  another LWP's fork and exec between the two inherits the descriptor.

**Tests** (`test_open_flags` in `usr/tests/boottest.c`): both flags by
path and from a directory descriptor, with creation and O_EXCL; and a
process that keeps changing a name between a file and a link while
another opens it with O_NOFOLLOW, which must never get the link's
target. Both on ext2 (the root) and on tmpfs, whose types the test
checks; the flags also through a loopback mount of each.

## xbps built, without OpenSSL (2026-12-20)

xbps (`contrib/xbps`, two-clause BSD) is imported and built by
`mk/xbps.mk`, without its configure script: libxbps and libarchive are
linked into each of its fourteen programs.

- **Its paths are /opt's**: the package database is in `/var/opt/xbps`,
  downloaded packages in `/var/opt/xbps/cache`, the administrator's
  configuration in `/etc/opt/xbps.d`. The base's defaults are in
  `/usr/share/xbps.d`, which holds only a commented sample: no
  repository is set. The base does not make the directories under
  `/etc/opt` and `/var/opt`, so clearing those trees still leaves the
  base as it was. The manual pages get these paths as the image is made.
- **Nothing yet keeps a package under /opt.** xbps unpacks whatever
  paths a package has.
- **Hashes are libsig's.** A small header stands in for OpenSSL's
  `sha.h`, so xbps's own sources did not change for it.
- **There is no TLS.** libfetch does HTTP, FTP and files. An https URL
  is refused by name before any connection is made, a redirect to one
  included.
- **No signature is good until the ed25519 ones** (phase 3). The RSA
  code is not built; its stand-ins find every signature bad, import no
  key and refuse to sign. xbps installs from a remote repository only
  on a good signature, so it refuses to. From a local repository, a
  path, it checks the SHA-256 in the index, as upstream does, and that
  works in full. The index of a remote repository is still fetched and
  read unsigned, for searching.
- **One upstream file is left out for its licence**: `pubkey2fp.c`
  reserves all rights and grants nothing. ed25519 keys do not need it.
- **libc exports `fdatasync` and `posix_madvise` with no system call
  under them**, and each complains when called. xbps uses `fsync` for
  the first and goes without the second, which is only advice.

**Tests** (`usr/tests/xbps.sh`, in utiltest): packages made, indexed
and searched; installed under /opt with a dependency; a changed file
found and put back; an update that keeps a changed configuration file
and removes a file the new version lacks; a package that is not the one
indexed refused; removal; fetching by HTTP and from a file; https, and
a remote package with no signature or a forged one, refused.

## xbps's signatures (2026-12-20)

Phase 3 of the plan: `usr/lib/compat/xbps/sig.c` checks and `sign.c`
signs, through libsig, in place of upstream's RSA. A repository has,
beside its packages, `ARCH-repodata` with its `.sig` and `.pub`, and a
`.sig` for each package. All are signify's files, so signify checks
them by hand.

- **Nothing remote is parsed unchecked.** The signature and key are
  short text read by libsig; the index is read into memory once,
  checked there, and given to libarchive and the plist parser from that
  same memory. It is checked again each time the kept copy is opened.
- **A package must be signed and must be the one in the index.** The
  signature alone would let any package the key ever signed stand in
  for another, or an old version for a new one; so the SHA-256 in the
  signed index is compared for remote packages too, which upstream does
  only for local ones. Packages in the cache are checked again.
- **An index says when it was signed and for which architecture**, in
  its `index-meta`. One older than the kept one is refused, and the
  kept one stays in use. No separate record of the newest time is
  needed: the kept index is it. `xbps-rindex` makes each time later than
  the last, whatever its clock says.
- **Keys are trusted per repository**, a change from the plan, which had
  one directory for all. A key accepted for a repository is in that
  repository's directory under `/var/opt/xbps`, as `trusted.pub`, and
  good for it alone, so the owner of one repository cannot sign for
  another. Keys in `/usr/share/xbps.d/keys` (the base's) and
  `/etc/opt/xbps.d/keys` (the administrator's) are good for any.
- **The question is asked once, and its default is no.** `-y` does not
  answer it. A repository already in use that turns up with another key
  is refused, not asked about; the message says which directory to
  remove if its owner did change keys.
- **`file://` is a remote repository**, signed, as for one on a disc or
  a stick from elsewhere. A plain path is local, and trusted as its
  directory is: only the hashes are checked.
- **`xbps-rindex --sign` signs the index**, where upstream's only put a
  public key in it, and is needed after each change. `--add` and
  `--clean` do it themselves if given `--privkey`, and otherwise warn.
- **Belka's own key is still to be made.** Its public half goes in
  `usr/share/xbps.d/keys/`, from which the image gets it; the secret
  half is never in the tree.

**What this does not stop:** a server or network that serves the same
old index for ever, since nothing says how old is too old; one
repository's index served as another's, if both are signed by one key;
and `xbps-query -R`'s listing of files in a package not yet fetched,
which reads the package unchecked, as upstream does. It installs
nothing.

**Tests** (`usr/tests/xbps.sh`): an index with no signature, a forged
or empty one; a new key unanswered, refused and accepted; a package
changed on the server or in the cache, or replaced by another signed
one; an index changed, replaced by an old one, signed by another key,
for another architecture, or changed after it was kept; the
administrator's key; a locked secret key; `-M` and `file://`; and
signify on what xbps-rindex signs.

## Signals and a socket's requests (2026-12-20)

A socket's request to its transport (bind, connect, taking a connection)
is no longer given up for a signal while its acknowledgement is awaited
(`tpi_request`, with `IO_NOSIG`). The transport has acted by then, and
the socket would not know it. `accept` was where it showed: a signal in
its first wait lost the connection, whose client then waited for ever,
and one in its second closed the connection just taken, a reset.
tcpserver met both, by the SIGCHLD of the child before; the tests of
xbps found it.

The wait is short: the answer is made in the request's own block
(`TPI_REQSZ`, now big enough for IPv6's addresses) while the request is
handled, and at most waits its turn behind other work in the transport.
Options are the exception and can still be interrupted: their answer
needs a new block, which there may be no memory for. Waiting for a
connection, for one to be made, or for data is interrupted as before.

`tcptest` has a server take connections under constant signals, with
other traffic keeping TCP busy; without that traffic accept seldom has
to wait, and the test shows nothing.

## The base system's parts as packages, and building one (2026-12-20)

**Decided** (phase 4 of the xbps work): xbps shows parts of the base
system as packages nothing can change.

- **Five parts:** `world`, `kernel`, `ukiyoe`, `compiler`, `bintools`,
  each a property list in `/usr/share/xbps.d/base` (in the tree at
  `usr/share/xbps.d/base`). `tools/mkroot.sh` installs those the image
  has, with the release from `sys/sys/version.h`: `world-0.3_1`. The
  parts say what packages need to know, their shared libraries and the
  programs others look for by name (`make`, `pkgconf`, `zsh`, `gcc`),
  not every file.
- **Read, never written:** libxbps adds them to its package database in
  memory each time it opens it, and leaves them out when it writes it. A
  new release brings new files, and there is nothing to migrate.
- **Unchangeable in the library**, not only in the programs: a
  transaction that would update, replace, hold or remove one fails, with
  or without force. A package wanting a newer base is refused (status
  19), as with any dependency that cannot be met.
- **A damaged part is ignored with a warning**, so one bad file does not
  stop every package operation; what depended on it is then unmet.

**Building** is Void's xbps-src, in a repository of its own (a fork,
branch `belka`; its README.belka lists the changes).

- **The build root has no base in it.** `chroot-style/belka.sh` shows the
  running system's `/sbin` and each directory of `/usr` read-only, with
  `/bin` a link, so a build uses exactly the base it is for and cannot
  change it, and there is no base-chroot to make or keep up to date.
  `/usr/people` is left out: a build does not see home directories, and
  lofs cannot show a directory that the root itself is in. For that
  reason the build directories are beside the package tree, too.
- **zsh runs it**, with a prelude for what only bash has.
- **Packages are confined to `/opt`, `/etc/opt` and `/var/opt`** by the
  last check of a build. xbps itself does not check this.
- **ld strips, strip(1) does not.** GNU strip moves the segments of what
  illumos ld links, and the program no longer runs ("not executable");
  packages are linked with `-Wl,-s`, and strip is for archives.
- **Libraries that are empty:** `libm.so` and its like, in the compiler's
  SDK, have nothing in them, but gcc itself is linked with `libm.so`. The
  `compiler` part names them, so what needs one says so. Packages are
  linked with `-z ignore`, which leaves them out.

**lowdown 3.2.1 is the first package:** built as an ordinary user,
installed, linked against by another package, and removed. It needs only
`world`. The builds were run by hand in a test machine; the fork is not
in this tree, so `utiltest` checks the parts and the build root alone.

**Found on the way, in the base:**

- mlibc's `mktemp` only panicked; it works now. `mkstemp`, `mkdtemp` and
  `tmpfile` named their files 000000, 000001 and so on; the names are
  random now.
- mlibc's `fflush` asked for the position of a stream with nothing to
  give back. If its descriptor had become a pipe (a shell's standard
  output) the flush failed, and zsh reported a write error.
- zsh was built to use `/dev/fd`, which Belka has not, for `<(...)`.

**Not done:** the kernel still runs no `#!` scripts, so xbps-src names zsh
wherever a script is started by another program; Belka's signing key; and
checksums of base files, which the parts do not list.

## The link-editor's changes for glibc (2026-12-21)

`contrib/illumos-ld` moves on by four commits. Three let it link against
glibc: indirect functions in shared objects, unwind entries after padding,
and `-z noosabi`. Belka uses none of them. The fourth corrects the second:
the unwind search table was sized by a count that still stopped at the
first padding, so an `ld -r` object could have more entries written than
there was room for. The kernel, libc and userland were linked with it by
both compilers and pass every test, and Belka's own `ld`, built from it,
builds lowdown.

## The kernel runs `#!` scripts (2026-12-21)

**Decided:** `execve` of a file that begins with `#!` runs the interpreter
its first line names (`sys/kern/kern_exec.c`). Until now the kernel
refused every script, and only the shells and `execvp` ran them, `execvp`
with `/bin/sh` whatever the line said; the earlier sections that say so
no longer hold.

- **The line:** blanks may follow `#!`. The first word is the
  interpreter's path; the rest of the line, less blanks at its ends, is
  one argument, not split. The line is at most 1024 bytes with its
  newline, which may be missing at the end of the file.
- **What it gets:** its own path, that argument if there is one, the
  script's path as `execve` was given it, and the caller's arguments
  after the first.
- **Set-user-ID and set-group-ID are ignored on a script.** The
  interpreter opens the script by name, which by then can name another
  file. The interpreter's own bits count, as for any program.
- **The interpreter is not itself a script:** `ENOEXEC`. A line naming
  none, too long, or with a zero byte in it is `ENOEXEC` as well. An
  interpreter that is missing is `ENOENT`, as for the script itself.
- **`ps` shows the script's name**, and the interpreter's arguments.
- **A file with neither ELF's header nor `#!`** is still `ENOEXEC`, and
  `execvp` still gives it to `/bin/sh`, as POSIX asks.

A script for an interpreter Belka lacks (`#!/bin/bash`) now fails, with
`ENOENT`. `execvp` used to run it with mksh, which might work or half
work.

dhcpcd's change for its hook, and xbps-src's naming of zsh, are undone.

## sysinstall: the plan (decided 2026-12-21)

Settles what [sysinstall and
packages](#sysinstall-and-packages-the-base-in-filesets-xbps-for-opt-decided-2026-12-17)
left open, and changes two of its points.

- **Filesets**, to begin with:
  - `kernel`: the kernel and the boot loader, in `/stand`.
  - `world`: libc, the shells, utilities and services, and the manual
    pages, which are world's and not a set of their own.
  - `compiler`: GCC, GNU binutils, the headers and static libraries,
    and GNU make. It is marked GPL, and holds what GPL programs the
    base has: `bintools` goes into it, and `make` comes with it.
    `world` has `bmake`.
  - `xbps`, and `ukiyoe`.

  `kernel` and `world` are essential and cannot be deleted.
  Personalities, an X server and optional libraries are later ones.
- **`-i` and `-d` act at once** (changed: they were to be staged). An
  optional fileset replaces nothing that the running world uses.
- **`-u` is staged** and applied at the next boot, before services
  start. A journal lets an apply cut short be finished. What it
  replaced is kept, to go back to.
- **A new kernel** is put on the boot partition when the upgrade is
  staged, and the old one stays in the boot menu. The new kernel
  applies the rest, then starts the system again. Booting the old
  kernel applies nothing.
- **Naming a fileset takes what it needs**: `-u world` takes `kernel`
  too, since a world may need its kernel's calls. `-u` alone takes
  every installed fileset.

**Milestones:**

1. **The running system:** `-i`, `-d`, `-u`, listing, verifying, going
   back; and the images built from filesets, the build failing for a
   file that no fileset, or more than one, claims.
2. **A new root:** `sysinstall -i world kernel -n /dev/ud1p2`. The
   partition has a file system already; the kernel goes to that disk's
   EFI system partition, and the boot menu and `vfstab` are written.
3. **For an installer:** a native `newfs` for XFS, from the image
   builder's.

## sysinstall: the running system (2026-12-21)

Milestone 1 of [the plan](#sysinstall-the-plan-decided-2026-12-21).
`usr/sbin/sysinstall`, static, in `/sbin`; `sysinstall(8)`.

**Filesets:**

- **`tools/filesets` lists each one's files**, and `tools/mkfilesets.sh`
  divides every root image by them. The build fails for a file that is
  in no fileset, or in two. World's programs and shared libraries are
  named one by one; its manual pages, licences and the like by pattern.
  Tests are listed as being in none.
- **A manifest is text**, a line for each file: its kind, mode, owner,
  size, SHA-256 and path. The installed ones are
  `/var/adm/sysinstall/NAME`, written by the image build, so an image
  knows what it has from its first boot.
- **Two kinds of file are not simply replaced.** *Configuration* (`/etc`)
  is, if it is as the last release had it; if it was changed here, the
  new one is put beside it as `NAME.new`, and only if the release
  changed it too; if it was removed, it stays so. *State* (`rc.conf`,
  `vfstab`, the logs, the account history) is made if missing, and
  never touched: it is this machine's from the start.
- **`compiler` has the headers and static libraries**, all of
  `/usr/include` and `/usr/src`, `make` and GNU binutils. The
  `bintools` package entry is gone; `make` is `compiler`'s to provide.
- **xbps sees what is installed**: each fileset brings its own entry in
  `/usr/share/xbps.d/base`.

**Releases** (`make release`): a directory with each fileset's manifest
and archive (tar, zstd), and the file `release`, with the hashes of all
of them. That file is what is signed, by signify, away from the build.
sysinstall takes no unsigned release and has no option to. The keys are
in `/usr/share/sysinstall/keys`; Belka's own is still to be made. An
archive's hash is checked before it is unpacked, and each file's again
after.

**Changes:**

- **All are one mechanism.** The filesets to be are compared with the
  files that are, not with the manifests of before, so a damaged file
  is put right on the way, and `-u` with the same release is a repair.
  What differs is unpacked to `/var/adm/staging`, with a plan: a line
  for each step. `-i` and `-d` carry it out at once, `-u` at boot.
- **The apply** first writes the plan that undoes it, then does each
  step. A file is put in place by one rename, after the old one gets a
  second name under `/var/adm/previous`; so a path always names the old
  file or the new, and a step already done is known by its staged file
  being gone. Cut short, it is run again from the start.
- **Going back (`-b`)** is that undoing plan, staged. It leaves another,
  so `-b` again goes forward. It is refused if one of its filesets was
  installed or deleted since.
- **`init` runs it**, in place of `/etc/rc`, if there is a staged
  change: `/etc/rc` is a file it may replace. Afterwards the system
  starts again. If there is nothing it can do (a read-only root, or the
  old kernel), it goes on to `/etc/rc`; if it fails part way, that is a
  single-user shell.
- **The base has to be on one file system**, which is checked.

**The kernel:** the boot loader reads FAT only, so what is booted is a
copy, on the EFI system partition that `/etc/vfstab` names at
`/stand/efi`. A new kernel gets its own name there, `boot/belka-BUILD`,
and only then is the menu replaced. The new entry has `upgrade=BUILD` in
its arguments; that is how the apply knows it is running on the kernel
the change came with. `sysinfo` gained `SI_BOOTARGS` to read them.
Without such a line in `vfstab` (a system booted from an ISO), the
kernel goes to `/stand` only, and nothing waits for it.

**Tests:** `usr/tests/sysinstall.sh`, in utiltest, on small filesets:
releases altered in each part, paths that climb out, files in the way,
damage, configuration, and a change cut short at each place where that
could matter (`SYSINSTALL_CUT`), then finished and undone. `make
test-sysinstall` upgrades a whole system on a disk that boots by UEFI,
XFS by default, with a new kernel, libc and linker: once with the old
kernel booted, then with the new, then back, and forward again.

**Not done:** milestone 3. A staged change needs room for the
files that differ, and the old ones keep theirs until the next upgrade.
On ext2, which has no journal and no fsck here, a power cut while the
change is made leaves the root read-only at the next boot, and the rest
waits until it is repaired elsewhere; XFS recovers by itself.

## sysinstall: a new root (2026-12-21)

Milestone 2 of [the plan](#sysinstall-the-plan-decided-2026-12-21):
`sysinstall -i kernel world -n /dev/vd1p2`, for an installer to build on.

- **`-n partition` names the root** that `-i`, `-d`, `-u`, `-l` and `-v`
  act on. It is mounted on a directory of its own under `/tmp`, which
  becomes sysinstall's working directory: the base's paths
  (`var/adm/sysinstall`, the staging, the files) are relative to it, and
  `/` is that directory for the running system. The release, its keys
  and `sysinstall.conf` are the running system's.
- **Every change is made at once**, `-u` too: nothing runs there.
- **The partition has a file system already**, XFS or ext2, which the
  mount table names; making one is milestone 3.
- **A new or changed kernel goes to the disk's EFI system partition**,
  the first of its type in the disk's GUID partition table, as
  `boot/belka`, with the loader as `EFI/BOOT/BOOTX64.EFI`; a menu that
  starts it is written there if there is none. The ESP needs a FAT file
  system. Without one, the kernel stays in `/stand`, with a warning.
- **A new world's `/etc/vfstab`** names the partition as the root, with
  its type, and the ESP at `/stand/efi`.
- **Names are the running system's** (`vd1p2`): the menu's `root=` and
  the vfstab. A disk that boots as another (alone, as `vd0`) needs them
  changed; the kernel has no other way to name its root yet.
- **Options may follow the filesets**, as in the plan's example.

**Tests:** `make test-sysinstall` gives the running system a third disk,
an empty ESP and an empty XFS, installs `kernel` and `world` there from
the release, adds and removes `ukiyoe`, refuses a FAT root and a whole
disk, then boots that disk by itself and verifies it.

## Ports: the plan (2026-12-21)

**Decided:** a small set of packages for Belka, built with xbps-src from
the fork (github.com/Kazuo-Kuroi/xbps-src, branch `belka`): build tools,
scripting languages and curses programs, about twenty. No games, no
Python, and nothing that needs CUPS, Avahi, D-Bus or systemd.

- **In the base already, so not ports:** make, bmake, m4, flex, byacc,
  pkgconf, samurai (ninja), muon (for meson, which is Python), less, vi,
  ctags, file, mandoc.
- **Phase 1, groundwork:** `iconv`, `getrandom`, `arc4random` and
  `strtonum` in libc; curses and terminfo as shared libraries of the
  base, with headers; config.sub and libtool knowing Belka; one command
  that builds every port into a signed repository. First ports: Lua 5.4,
  expat, bzip2, pcre2.
- **Phase 2, languages and build tools:** Perl (its own Configure, not
  perl-cross; no gdbm or db), GNU m4 (autoconf needs it), autoconf,
  automake, libtool, CMake (no Qt, no Sphinx), Tcl, SQLite.
- **Phase 3, curses:** libevent, tmux, Vim (terminal only), nano, mg,
  ncdu, nnn, cscope. Not htop (it needs a back end for each system) or
  mc (glib).
- **Phase 4, network:** a TLS library, CA certificates, curl, git
  without Rust, Tk or glib. xbps itself stays without TLS.
- **Curses is the base's**, NetBSD's. ncurses is a port only if a program
  cannot use it.
- **GPL programs may be ports.** They are optional and under `/opt`. GPL
  shells still may not, here or anywhere.
- **No translations:** libc has no gettext, and ports are built without.
- **posix_spawn stays unapproved:** ports use fork and exec.
- **Only ported templates are in Belka's repository.** The fork keeps
  Void's others as they are.

## Ports, phase 1: the groundwork and seven ports (2026-12-21)

**Built:** what the plan above lists for phase 1. The ports are bzip2,
expat, libedit, lowdown, Lua 5.4, pcre2 and zlib; zlib and libedit were
added because others need them. All were built on Belka by `belka-ports`,
a script in the fork that builds the ports in its list and can sign the
repository, then installed and tried in a test machine.

**In libc:**

- **iconv** converts through code points: UTF-8, UTF-16, UTF-32, UCS-2,
  `WCHAR_T`, ASCII, ISO 8859, KOI8 and the common PC and Windows code
  pages, with `//TRANSLIT` (a question mark) and `//IGNORE`. No East Asian
  sets. An unmarked UTF-16 or UTF-32 is big-endian, and one written gets
  a mark.
- **arc4random** asks the kernel each time, so there is no state for a
  fork to copy. It replaces the compat library's, a small generator
  seeded from the clock. `passwd` made its salts with that one, and cron
  and mandoc used it too.
- **getrandom** never blocks, and **strtonum** is OpenBSD's in behaviour.
- **`__STDC_ISO_10646__` is defined** by libc's headers, as Belka's gcc
  does not include `<stdc-predef.h>` by itself.

**curses and terminfo** are `libcurses.so.1` and `libterminfo.so.1`, with
headers and pkg-config files, part of `world`. What they use of the compat
library is inside them and hidden. `vi` uses them. The installed headers
have the few words they need of NetBSD's `<sys/cdefs.h>` written in, as
libc has no such header.

**In the fork:**

- **libtool treats Belka as Solaris**, whose linker it has. A hook edits
  libtool's part of each configure script, so that packages need not be
  put through autoconf again. `-R` is handed to the linker.
- **`NM` is `nm -p`:** Belka's nm prints System V's table, and scripts
  read BSD's.
- **readline is libedit**, BSD-licensed.

**Found on the way, still open:** Belka's gcc passes `-z defs` even for a
shared library, and ld takes the first such setting, so a module that uses
symbols of the program loading it links only with
`LD_OPTIONS="-z nodefs"`. The compiler's specification should ask that of
programs alone; it is to be changed before Perl, whose modules need it.

## Private vnodes: releases under way are counted (2026-12-21)

**The fault:** a thread dropped a tmpfs file's last reference and, before
it had `tm_lock` in `VOP_INACTIVE`, another looked the file up, removed or
replaced its name, dropped the reference in turn and freed the node. The
first then used freed memory, and the kernel panicked. A boot test met it
once; `usr/tests/tmpfsrace.c` brings it about in a minute or less.

**Chosen:** `v_ninact` counts the `VOP_INACTIVE`s under way on a private
vnode. tmpfs frees a node only if `vn_unused()` finds no reference and no
such call but its own; the last of them frees it. The name cache is purged
before that is asked, as it is the only other source of references.
A pty's slave had a narrower fault of the kind: it let go of `pty_lock`
before it was done with the vnode.

## Ports, phase 2: the build tools (2026-12-21)

**Built:** GNU m4, Perl 5.42, autoconf, automake, libtool, Tcl 8.6 and
SQLite 3.55, as the plan lists them for phase 2. Each was built on
Belka, installed into a test machine and tried there: Perl's own XS
modules, compression, threads and Encode, and a module built with
MakeMaker; Tcl and SQLite with a script each; autoconf, automake and
libtool with a project that has a shared library, which runs.

**CMake 4.5** came later in the phase. It builds, without its curses
and Qt front ends, and configures, builds and installs a project with a
shared library. Its first `cmake` went wrong at once: it handed `fopen`
a C++ symbol's name as the mode. The fault was illumos ld's. It merges
the strings of all `.rodata.str1.1` sections into one section it makes
from a template, the last of them, and the made section took that one's
name. In CMake's link the last was a `.gnu.linkonce.r.*` section of
libstdc++, and a section of that name is one copy of a COMDAT group: the
link-editor took the merged section for a second copy and dropped it,
with all the strings. The merged section now has the name of its output
section, `.rodata`. The bootstrap `cmake` had escaped only because its
last string section was another. compilertest links a program whose last
string section is such a one.

**The compiler** asks `-z defs` of programs alone. A shared library may
leave symbols for the program that loads it, as Perl's and Lua's modules
do; Belka's own libraries still ask for the check themselves. This
closes what phase 1 left open.

**exec's limit is 256 KB** (NetBSD's), up from 64 KB, and libc reports
the kernel's figure through `sysconfig`. mlibc said 2 MB, Linux's, so
`xargs` made command lines that exec refused; xbps-src met it while
packaging Perl. The initial stack is at least 4 MB, enough for that much
of one-byte arguments and a pointer to each.

**In libc:**

- **`fflush` and `fseek` count what `ungetc` pushed back** on an input
  stream, as POSIX says, so the file offset is where the program has
  read to. gnulib's check for this kept GNU m4 from building.
- **`mkdtemp` is declared for POSIX 2008**, where it came in, not only
  for 2024.
- **`fopen` takes `t`**, a common extension meaning text, without
  complaint.
- **`scanf` takes a lone zero as a number.** A leading `0` was set
  aside to look for `0x` and not counted, so `sscanf("0", "%lg", ...)`
  matched nothing. CMake compares numbers so: to it 1 was not greater
  than 0, and its saved check settings were never restored.
- **`<sys/ioctl.h>` gives `struct winsize`**, as glibc and the BSDs do
  beside `TIOCGWINSZ`.
- **`posix_madvise` takes advice**, a hint POSIX lets the system ignore,
  and refuses only an unknown kind. It said nothing was there, and
  `patch` printed libc's complaint each time it ran.

**In the fork:**

- **GNU m4 is `gm4`**, as the base has BSD's `m4`. GNU programs that
  share a name with one of the base's take a `g`.
- **Perl** uses its own Configure with hints for Belka, threads, and the
  system's zlib and bzip2. It installs to /opt like the rest.
- **libtool, Tcl, SQLite and CMake** each have a small patch so that
  their build systems know Belka: libtool and CMake treat it as Solaris
  for linking, and CMake's libuv uses its portable poll and statvfs code.
- **config.guess knows Belka**, and SQLite's configure is given that
  copy in place of its own.
- **GNU info pages** are installed, but no directory of them is kept:
  the base has no `install-info`.

**Found on the way, still open:**

- Belka's libc shows BSD and GNU extensions only to programs that ask
  for them with `_DEFAULT_SOURCE` or the like, where glibc and the BSDs
  show them unless a program asks for strict POSIX. Ports that assume
  the latter need a flag: CMake's libuv, curl, libarchive and expat
  did, and ask on Belka as they do on Linux.
- frigg's `printf` stops the program on a `#` flag with `%s`, which C
  leaves undefined and other libcs ignore. SQLite's own `jimsh` uses it,
  so SQLite's configure runs under Tcl's `tclsh` instead. frigg is
  fetched by mlibc's build, and Belka has no way yet to patch it.

## The runtime linker and a missing library (2026-12-22)

A program whose library could not be found died at its start of
SIGABRT, with a core and only "mlibc: panic" after the library's name.
mlibc's runtime linker took a missing DT_NEEDED library for an internal
fault. It now prints the program, the library and what needed it, as
`ld.so.1: prog: libfoo.so.1: not found (needed by prog)`, and exits
with 127, the status of a program that could not be started.

`dlopen()` went through the same code, so a library with a missing
dependency took the whole program down. It now fails: `dlerror()` names
the missing library, and the objects that call loaded are unmapped and
forgotten, so a second attempt fails the same way, and `RTLD_NOLOAD`
finds nothing. Nothing is linked or entered in a scope before every
dependency is found, so there is no more to undo. compilertest checks
both cases.

## Ports, phase 3: curses programs (2026-12-22)

**Built:** libevent, Vim (for the terminal), nano, mg, ncdu 1.22, nnn
and cscope, with musl-fts for nnn. Each was built on Belka, installed in
a test machine and run there on a pseudo-terminal: Vim, nano and mg each
edited and saved a file, and ncdu, nnn and cscope drew their screens and
quit. libevent uses epoll.

**tmux is not a port yet.** It builds, but it will not start without a
UTF-8 locale, and Belka has none: mlibc knows C and POSIX, both ASCII,
unless locale data in glibc's format is installed. Its template stays in
the fork, out of the list, until Belka has a UTF-8 locale. (It has one
now, and tmux is a port: see "UTF-8 locales", below.)

**All of them use the base's curses**, NetBSD's, which has the wide
character functions; none needed ncurses. A program that calls terminfo
itself (`tgetstr`, `setupterm`) links `-lterminfo` as well as
`-lcurses`: ld does not let a program take symbols from a library it
only reaches through another. ncdu insists on `<ncurses.h>`, and is
given `<curses.h>`.

**What the ports lacked, and got in the fork:**

- **Vim** turns on its feature macros on Linux, Cygwin and Hurd alone;
  a patch adds Belka. It is one build: no X11, GTK, interpreters, ACL or
  translations, and its terminal library is terminfo. Its `ex` and
  `view` are `vim-ex` and `vim-view`, so the base's `vi` and `ex` stay.
- **mg** wants libbsd on systems it does not know. Its makefile has a
  branch for Belka, and it brings `<sys/tree.h>` (the BSDs' red-black
  trees, as Void has them for musl), NetBSD's `fparseln`, read through
  `getline`, and the `_SAFE` list loops that glibc's `<sys/queue.h>`,
  which is libc's, lacks.
- **nnn** needs `fts`, which libc has not: musl-fts, Void's for musl.
- **libevent** is built without OpenSSL until there is a TLS library.

**In libc:** `sysconf` gives `_SC_SIGSTKSZ` and `_SC_MINSIGSTKSZ`, the
constants of `<signal.h>`; Vim sizes its signal stack so.

## UTF-8 locales (2026-12-22)

mlibc knew C and POSIX, both ASCII, and any other locale only from data
in glibc's format, which Belka does not ship. tmux will not start
without a UTF-8 locale, and programs that care about characters (grep,
sed, ls, wc, Vim, nano) treated every byte as one.

**A UTF-8 locale built into libc, with no data files.** A locale name
whose codeset is UTF-8 (`C.UTF-8`, `en_US.UTF-8`, `de_DE.utf8`), for
which no locale data is found, now loads as C with a UTF-8 LC_CTYPE:
`nl_langinfo(CODESET)` is `UTF-8`, `MB_CUR_MAX` is 4, the multibyte
functions encode and decode UTF-8, and the wide classes and case maps
are Unicode's. Its other categories (numbers, dates, money, collation,
messages) are C's; the name is kept as asked, so `setlocale(LC_ALL,
NULL)` gives it back. musl's C.UTF-8 is the model. Any other codeset
still needs data, and fails without it.

- **The tables** are glibc's three-level format, which mlibc's
  classification code already reads, so nothing there changed. They
  are generated from Unicode 18.0.0's `UnicodeData.txt` by
  `contrib/mlibc/scripts/gen-utf8-ctype.py` into
  `options/internal/generic/utf8-ctype-tables.cpp` (about 100 KB in
  libc). The classes are the usual ones: `alpha` is the letters, `Nl`,
  and decimal digits but 0-9 (POSIX keeps `digit` to those); `space`
  and `blank` leave out the no-break spaces; U+2028 and U+2029 are
  `space` and `cntrl`, not `print`. ASCII is classified exactly as in
  C, which the generator checks. Case maps are the simple ones.
- **Bytes stay C's:** `isalpha(0xE9)` is false and `toupper(0xE9)` is
  0xE9 in UTF-8, since a byte above 0x7F is part of a character, not one.
- **Unicode's data is under the Unicode License v3**, which asks for its
  notice with copies: `contrib/mlibc/LICENSE.unicode`, installed beside
  mlibc's licence in `/usr/share/licenses/mlibc`.
- `wcwidth` was already Unicode's and locale-free, and is unchanged.

**NetBSD's regex is built with NLS**, as the 2026-12-20 entry left for
this day: in a UTF-8 locale a dot, a bracket, a class and `REG_ICASE`
see characters, not bytes; in C, where `MB_CUR_MAX` is 1, it keeps to
its byte matcher. Two things had to change for it:

- **`NONCHAR` assumed a signed `wint_t`.** The matcher marks "no
  character" with values below `CHAR_MIN` and tests `c <= OUT`.
  NetBSD's `wint_t` is `int`; GCC's and Clang's on x86-64, which mlibc
  uses, is `unsigned int`, so every character was "no character" and a
  dot matched nothing. It compares as `int` now (marked "Belka" in
  `engine.c`). The byte-only build had its own `short wint_t` and never
  showed it.
- **grep's fast matcher took a dot for any byte.** It is no longer used
  for a pattern with a dot when `MB_CUR_MAX` is above 1; such patterns
  go to regex.
- The regex objects now depend on regex's private headers and on
  `engine.c`, which `regexec.c` includes; editing them rebuilt nothing.

A byte that is no character of UTF-8 (0xA0 alone, say) is matched by no
dot, as in glibc and FreeBSD, and still crashes nothing.

**Checked:** libctest (the locale's names, `nl_langinfo`, `MB_CUR_MAX`,
`mbrtowc` and `wcrtomb` with a character of two and of three bytes, an
incomplete and an invalid sequence, classes and case maps, `newlocale`,
`LANG` through `setlocale(LC_ALL, "")`); utiltest (grep, its fast
matcher, sed and `wc -m` in UTF-8 and in C). In a VM: tmux builds,
starts, shows `café` in a pane and detaches; `ls -q` shows a UTF-8 file
name in UTF-8 and `??` in C; awk, expr, cut and nvi's own regex count
characters in UTF-8.

**tmux is a port**, back in `belka-ports.list`. It needs no `LANG`: it
tries `C.UTF-8` itself.

**Not done:** a `locale` command, and locale data for anything but
UTF-8's character types (collation, dates and messages stay C's).
`ex -s` with its output in a pipe complains that standard error is not
a terminal, in either locale, though the edit is made; that is nvi's,
not the locale's.

## Ports, phase 4: TLS, certificates, curl and git (2026-12-22)

**Built:** LibreSSL 4.4.1, ca-certificates (NSS 3.134), curl 8.24.0 and
git 2.56.1, on Belka by `belka-ports`, then installed and tried in a
test machine. xbps itself stays without TLS, as the plan has it.

- **LibreSSL is the TLS library**, not Void's OpenSSL: OpenBSD's, under
  ISC and OpenSSL's old licence, with libtls beside libssl and
  libcrypto. Void dropped it in 2021; its last template was the start.
  It installs to `/opt`, with its configuration in `/etc/opt/ssl`.
  Its configure does not know Belka and builds as for an unknown system,
  which takes `getentropy` and `arc4random` from libc; a patch has
  `getprogname` give `program_invocation_short_name`, not `?`. The
  sonames (`libcrypto.so.57`, `libssl.so.60`, `libtls.so.33`) are
  mapped to libressl in the fork's `common/shlibs`.
- **ca-certificates** is Mozilla's roots from NSS's `certdata.txt`, made
  into one bundle, `/etc/opt/ssl/cert.pem`, where LibreSSL looks by
  default, by Void's ISC-licensed `certdata2pem.c`. None of Debian's
  package: no `update-ca-certificates`, `run-parts` or hash links.
  LibreSSL's own `cert.pem` is left out, so the bundle has one owner.
- **curl** is over LibreSSL and zlib, with that bundle. No HTTP/2,
  brotli, zstd, libpsl, libidn2, libssh2, GSSAPI, LDAP or HTTP/3: none
  is ported.
- **git** is one package, without Rust, Tk (gitk, git-gui), Python,
  gettext, libsecret or the CVS and Subversion bridges. Its manual
  pages are its own prebuilt ones (asciidoc is Python). It uses its own
  regex, as libc's lacks `REG_STARTEND`, and libc's `arc4random`.

**Checked in a VM:** the bundle's 113 certificates parse; `openssl
s_client` reaches `s_server` over TLS 1.3 and verifies it. curl and git
reach a small HTTPS server (tcpserver, the xbps tests' shell server,
and a libtls front written for the test): curl fetches over TLS by
address and by name and refuses without the CA; git clones over https
and refuses without it, commits, clones locally, and `git grep -P`
counts characters in UTF-8 and bytes in C.

**In the base: man finds the ports' pages.** mandoc's default path was
`/usr/share/man:/usr/local/share/man`; Belka has no `/usr/local`, so
the pages ports put in `/opt/share/man` (Vim's, curl's, git's) were not
found. The path is `/usr/share/man:/opt/share/man` now. mandoc also
warned, on each page found outside its database, that the database was
outdated, even in a directory that has none; nothing indexes
`/opt/share/man`, so it now warns only where a `mandoc.db` exists
(marked "Belka" in `main.c`). utiltest checks that a page in `/opt` is
found.

**Not done:** git's netrc credential helper. (`apropos` and the ports'
pages, and curl's HTTP/2: see the next entries.)

## apropos finds the ports' pages (2026-12-22)

`apropos` and `whatis` read mandoc's database, `mandoc.db`, in each
directory of the manual path; nothing wrote one for `/opt/share/man`.

- **Each package with pages there keeps it up to date.** The fork's
  hook that writes a package's INSTALL and REMOVE scripts adds, to a
  package with files in `/opt/share/man`, a step after it is installed
  and after it is removed: the base's `makewhatis /opt/share/man`,
  from the root it is installed in. Not an xbps trigger, since Belka
  has none of Void's; a failure there fails nothing. Packages built
  before this need building again to have it.
- **At boot**, `/etc/rc.d/manpages` indexes `/opt/share/man` as it does
  `/usr/share/man`, when it has pages and no database: pages put there
  outside xbps.

Checked in a VM with lowdown: nothing before it is installed; after,
`apropos` and `whatis` find its three pages and `man` shows them with
no warning; after it is removed, nothing again.

## curl speaks HTTP/2 (2026-12-22)

- **nghttp2 1.70.0 is a port, its library alone** (`--enable-lib-only`):
  `libnghttp2` in `/opt`. Its programs (`nghttp`, `nghttpd`, `nghttpx`,
  `h2load`) need C++, libev and c-ares, and are left out.
- **curl is built with it** (`--with-nghttp2`), and offers `h2` by ALPN
  over LibreSSL, falling back to HTTP/1.1 when a server does not take
  it.

Checked in a VM, against a small HTTP/2 server written for the test
over libtls and libnghttp2, which offers only `h2`: `curl -V` lists
HTTP2; curl gets version 2, two requests share one connection, and
`--http1.1` is refused by that server. Against the HTTP/1 test server
of phase 4, curl falls back to version 1.

## /proc for a debugger, and dbx (2026-12-22)

**Decision:** `/proc` gains what a source-level debugger needs, keeping
System V Release 4.0's flat file per process, asked with `ioctl()` and
read and written at addresses: no directories and no text files. The
debugger is the user's dbx (MIT, `github.com/Kazuo-Kuroi/dbx`), which
gains a Belka back end over these ioctls.

- **Faults** (`<sys/fault.h>`, System V's numbers): `PIOCGFAULT`,
  `PIOCSFAULT` and `PIOCCFAULT`, and `PRCFAULT` and `PRSFAULT` in
  `prrun`. A traced fault stops the process (`PR_FAULTED`, the fault in
  `pr_what` and `pr_curflt`, its address in `pr_fltaddr`) before its
  signal is sent; a fault the tracer clears sends none. amd64 raises
  `FLTBPT` (int3, `%rip` past it), `FLTTRACE` (a step), `FLTILL`,
  `FLTPRIV` (a general protection fault), `FLTBOUNDS` and `FLTACCESS`
  (the page faults that would be SIGSEGV and SIGBUS), `FLTIZDIV` and
  `FLTFPE`.
- **Single steps** (`PRSTEP`): the trace flag on the chosen LWP, which
  stops with `FLTTRACE` after one instruction. A step over `syscall`
  ends at its return: left to the processor, the flag restored there
  would trap one instruction later. A forked child does not inherit a
  step. `PRSVADDR` resumes at `pr_vaddr`.
- **Breakpoints in text:** a write through the file to a page the
  process may not write copies the page if its mapping is private (a new
  fault type, `S_OTHER`), and the copy stays read-only to the process.
  Shared mappings and device memory refuse it.
- **Floating-point state:** `PIOCGFPREG` and `PIOCSFPREG`, a
  `prfpregset_t` (`PRFPREGSZ` bytes: the XSAVE image `<sys/ucontext.h>`'s
  `fpregset_t` holds), cleaned as `setcontext` cleans it.
- **Mappings:** `PIOCNMAP` and `PIOCMAP`, System V's `prmap` with
  `MA_READ`, `MA_WRITE`, `MA_EXEC`, `MA_SHARED`, `MA_BREAK` and
  `MA_STACK`, and Belka's `MA_ANON`. `PIOCOPENM` opens the file mapped at
  an address for reading, if the caller may read it; the descriptor is
  ioctl's value. For that, a vnode's ioctl now returns a value, as
  System V's did (`VOP_IOCTL`'s last argument); STREAMS ioctls already
  had one.
- **LWPs, Belka's own:** System V Release 4.0 had none, so its register
  ioctls were the process's. `PIOCNLWP` and `PIOCGLWP` list the LWPs
  (`prlwp`: the id, and `PR_STOPPED` or `PR_ASLEEP`); `PIOCSLWP` chooses
  the one the register ioctls and `PRSTEP` act on, which must be parked
  or the one that stopped. Each stop forgets the choice. One file per
  process still: no per-LWP files, no directories.
- **Not changed:** a process asleep in an interruptible call already
  stops at once (the stop interrupts the call, which is restarted), so
  attaching to a blocked program works.

**The SDK's `<sys/procfs.h>` is now the kernel's**, with
`<sys/fault.h>`, copied into the sysroot after mlibc's headers. glibc's
Linux one (`elf_prstatus` and the rest) is no longer installed on Belka.

**dbx's back end** (`src/target/NativeBelka.cpp`):
- Runs a program by having the child, before `exec`, trace its own
  `exec` exit, so it stops before its first instruction; attaches with
  `O_EXCL` and `PIOCSTOP`, and lets go with run-on-last-close.
- Stops on every signal, `FLTBPT` and `FLTTRACE`, and the exits of
  `exec` and the forks. Children inherit the tracing, so a child stops
  at a breakpoint it inherited instead of dying of it; dbx then gives it
  its memory back and lets it go, or follows it.
- Threads through `PIOCGLWP` and `PIOCSLWP`; registers through
  `PIOCGREG` and `PIOCGFPREG`; the program's load address from its ELF
  header in memory, found through `PIOCMAP`.

**Testing:** `proctest`, in `test-boot`, drives a second child through
a breakpoint written into its text (the parent's text checked
untouched), the `FLTBPT` stop and its `%rip`, `PRSVADDR` and one
`PRSTEP`, a step over `syscall`, MXCSR changed through `PIOCSFPREG` and
seen by the child, its mappings (text, data and stack) and `PIOCOPENM`,
and its LWPs, one and then two, the second chosen and its registers
read. dbx's own suite is to be run on Belka next.

**Not yet:**
- Watchpoints (the debug registers): dbx single-steps instead.
- Core files in dbx: Belka's notes are its own.
- A signal handler entered during a step keeps the trace flag in its
  saved context.

**Found by the new test:** SIGKILL woke a process's parked LWPs only
from a job-control stop, so a process stopped through `/proc` could not
be killed. It now always wakes them (`sig_jobctl`); `lwp_must_park`
already let them go with SIGKILL pending.

**Found by running dbx's suite on Belka (2026-12-22):**
- A step now runs only its LWP; the others stay parked until it stops
  (or exits). Otherwise another thread could run past a breakpoint dbx
  had taken out to step over. Belka's `PRSOLO` runs the chosen LWP alone
  in the same way without a step (dbx's `mt_resume_one`). A step left
  from a run that ended otherwise is forgotten at the next `PIOCRUN`.
- A forked child that inherits the tracing stops at the fork's exit,
  as the parent does, with the child's results (the parent's id, and 1),
  before its first instruction.
- `PIOCGFPREG` puts XCR0, the parts the image holds, in bytes 464-471,
  which the processor leaves to software and debuggers read.
- dbx's suite, whose expected output was made on Linux: 11 of its 21
  cases on Belka pass, and the rest differ only where mlibc or illumos
  ld do (addresses, start-up frames, uninitialized locals), except
  `__thread` variables, which dbx finds through glibc's thread control
  block, not yet mlibc's.

## System V IPC (2026-12-23)

Shared memory, semaphores and message queues, as System V had them:
`shmsys` (52), `semsys` (53) and `msgsys` (49), each with the operation
first, at SVR4's call numbers. The headers (`<sys/ipc.h>`, `<sys/shm.h>`,
`<sys/sem.h>`, `<sys/msg.h>`) use System V's values (`IPC_RMID` 10,
`IPC_SET` 11, `IPC_STAT` 12), and mlibc's Belka ABI headers now match
them instead of being Linux's; abicheck compares the two.

**Ids.** Each kind has 256 slots; an id is the slot plus the slot's use
count times 256, so a removed object's id is not soon reused. A key is
`key_t`, 32 bits. Permissions are the mode's read and write bits for
owner, group and others; only the owner, the creator or root may
change or remove an object.

**Shared memory.** A segment is an anonymous map (amap) that each
attach maps through segvn with the segment noted in its data, so
`fork` and a partial `munmap` keep the attach count right: an attach
counts as long as any piece of it is mapped. `shmdt` removes every
piece of the attach at that address. A removed segment's key is free
at once; its pages go with its last attach. One segment may be at most
a quarter of memory and all of them half.

**Semaphores.** `semop` applies all its operations or none, and waits
(counted in `GETNCNT` and `GETZCNT`) for the first that cannot. Belka
adds `semtimedop`, with a relative timeout, as Solaris and Linux have
it; mlibc's `semop` had been an unimplemented stub, and both now go
through a new `Semop` sysdep. `SEM_UNDO` adjustments are kept per
process and applied, clamped to 0..32767, when it exits.

**Message queues.** `msgrcv` picks by type (0 the oldest, more than 0
that type, less than 0 the lowest up to its size), gives `E2BIG`
unless `MSG_NOERROR`, and a sender waits for room in bytes and in
messages. A queue holds at most 64 KB unless root raises it.

**Listing.** System V's `ipcs` read kernel memory; Belka's has a fourth
operation in each call (`SHMIDS`, `SEMIDS`, `MSGIDS`) that copies out
the ids there are, which libc gives as `shmids`, `semids` and
`msgids`. `ipcs` then asks each for `IPC_STAT` and leaves out what the
caller may not read. `ipcs` and `ipcrm` are Belka's own, written from
POSIX's description, in `usr/bin`.

**Tests:** `usr/tests/ipctest` (with forked children for the waits,
inheritance, `SEM_UNDO`, signals, removal under a waiter, and a user
without permission), and utiltest checks of `ipcs` and `ipcrm`.

**Not yet:** `SHM_LOCK`, `IPC_INFO` and the other Linux extras; limits
settable at boot.

## POSIX timers (2026-12-23)

`timer_create`, `timer_settime`, `timer_gettime`, `timer_getoverrun`
and `timer_delete`, as Belka's calls 276-280, in
`sys/kern/kern_ptimer.c`; mlibc already had the front ends, and
Belka's sysdeps now fill them.

**Timers.** A process may have 32 (`_POSIX_TIMER_MAX`), on
`CLOCK_REALTIME` or `CLOCK_MONOTONIC` (and their aliases); the CPU-time
clocks are refused. They are kept in clock ticks, as the interval
timers are, so their resolution is the tick's (10 ms). A time of day
given with `TIMER_ABSTIME` is measured when the timer is set: setting
the clock later does not move it. An id carries its slot's generation,
so a deleted timer's id names nothing even when its slot is used again.
Timers go at exec and at exit, and fork does not copy them.

**Signals.** A timer signals the process with `si_code` `SI_TIMER`,
`si_timerid` and its value; without a `sigevent`, `SIGALRM` with the
timer's id as its value. While its signal is still pending, further
expirations are not posted but counted, and the count goes with the
signal as `si_overrun` when an LWP takes it (`sig_take` calls
`ptimer_taken`); `timer_getoverrun` gives that count. A real-time
signal is so queued once per timer, not once per expiry. siginfo gains
`si_timerid` and `si_overrun`, laid over `si_pid` and `si_uid`, with
`si_value` where it was; abicheck compares them with mlibc's.
`sigtoproc_locked` posts with `p_siglock` held, for the callout.

**SIGEV_THREAD** is libc's: a detached thread per timer, with every
signal blocked, waiting in Belka's `timer_wait` (281) and calling the
function once per wake; `timer_getoverrun` then gives the expirations
it covered, less one. `timer_delete` ends the wait (`ECANCELED`) and
the thread goes.

**Tests:** `usr/tests/timertest`, run by utiltest: the signal and its
information, overruns with the signal held off, a real-time signal
queued once, re-setting and the old setting, malformed times,
absolute and past times, `SIGEV_NONE`, `SIGEV_THREAD` and its end, the
limit, stale ids, fork and exec.

**Not yet:** timers on the CPU-time clocks; `SIGEV_THREAD_ID`; a timer
that follows a change of the time of day.

## Priorities, priocntl, load averages and the process limit (2026-12-23)

The kernel had time-sharing, round-robin and FIFO classes, but a user
program could only `nice` itself: `renice` changed nothing, and the
fixed-priority classes were for kernel threads alone. Now:

**setpriority and getpriority** (282, 283) act on a process, a process
group or a user's processes, as POSIX has them. The superuser may set
any; another caller only processes whose real or effective user is its
own real or effective user (else `EPERM`), and may only raise their nice
value (else `EACCES`). getpriority gives the least nice value of those
named. NetBSD's `renice` works over them unchanged. `p_nice` is now
under `p_siglock`, since setpriority walks the process tree under
`proctree_lock`, which `p_lock` does not follow.

**priocntl** (112, SVR4's number) is the System V interface to the
classes: `PC_GETCID`, `PC_GETCLINFO`, `PC_SETPARMS` and `PC_GETPARMS`,
over the id types of `waitid` plus `P_CID`, `P_UID` and `P_GID`. It has
three classes: SYS (the kernel's, not settable), TS and RT.

- TS's user priority, -20 to 20, is the nice value turned round
  (`NZERO` less it); its user priority limit is the most a process may
  raise it to, and only the superuser raises the limit.
- RT's priorities, 0 to 55, sit above every time-sharing priority and
  below `PRI_KERNEL`. Only the superuser enters RT or changes RT
  parameters. A quantum of `RT_TQINF` puts the process in the kernel's
  FIFO class, anything else in round robin.
- *A finite quantum is the system slice* (10 ticks) whatever is asked;
  `PC_GETPARMS` reports the slice. Per-process quanta wait until
  something needs them.

The class and priority are the process's (`p_schedcls`, `p_rtpri`,
`p_tsuprilim`, under `p_siglock`), inherited by fork and by new LWPs,
and kept across exec. A change is taken up by each LWP lazily: it bumps
`p_schedgen`, and an LWP whose `l_schedgen` differs re-enters its class
on its way back to user mode (`userret`), so a running thread is never
moved between class queues by another CPU. Returning from RT to TS, an
LWP joins a sibling's time-sharing job, its own empty job freed once the
spinlock is dropped.

libc's `sched_setscheduler`, `sched_getscheduler`, `sched_setparam`,
`sched_getparam` and the min and max calls are built on priocntl:
`SCHED_OTHER` is TS, `SCHED_RR` and `SCHED_FIFO` RT. `<sys/priocntl.h>`,
`<sys/tspriocntl.h>` and `<sys/rtpriocntl.h>` are Belka's own.
`priocntl(1)` lists the classes (`-l`), shows (`-d`) and sets (`-s`)
processes' parameters, and runs a command in a class (`-e`).

**Load averages.** A callout every five seconds folds the number of
user threads running or ready to run into the 1, 5 and 15 minute
averages, in fixed point with 11 fraction bits, decayed by e^(-5/60),
e^(-5/300) and e^(-5/900). `getloadavg` (284) returns them; libc's
`getloadavg(3)` scales them. Kernel threads are not counted. `uptime`
and `w` are Belka's own: the time up is `CLOCK_MONOTONIC`'s, the users
are utmpx's, and `w`'s idle time is the terminal's access time, its
command the newest process with that controlling terminal.

**RLIMIT_NPROC** (7) limits the processes a real user may have. Each
user's count is kept in a small hash under its own lock, moved when a
process is made or freed and when its real user changes; a zombie still
counts until it is reaped. fork and sproc refuse with `EAGAIN` at the
limit, unless the caller is the superuser. The default, soft and hard,
is 4096, a quarter of the process table. mksh calls it `ulimit -p`,
zsh `ulimit -u` (its configuration now says it has it), tcsh
`limit maxproc`.

**Fixed on the way.** mlibc's `getpriority` returned 0, not -1, on an
error; it now returns -1 with errno set. mksh's and tcsh's objects now
depend on the sysroot, so a new libc header rebuilds them.

Tested by `priotest` (setpriority on processes, groups and users with
their permissions; priocntl and sched_* for TS and RT, inherited by
fork and threads, and back; the load average under three busy children;
the process limit, zombies included) and utiltest's checks of renice,
priocntl, uptime, w and the shells' process limit.

Not yet: per-process RT quanta; counting kernel threads in the load
average; `who`.

## IUTF8 and adjtime (2026-12-23)

The last two gaps of the kernel review.

**IUTF8.** In canonical mode an erase took one byte off the line, so
backspace over `é` left half a character for the program to read, and
the echo was wrong for wide characters. The terminal now has `IUTF8`
in `c_iflag` (0040000, the bit Linux and the BSDs use; SVR4 had none):
with it, an erase takes a whole UTF-8 sequence, its continuation bytes
with the byte that leads them (but never an ASCII byte before a stray
continuation), and erases as many columns of its echo as it took: none
for a combining mark, two for the wide East Asian scripts and emoji,
from a small table of ranges in `tty.c` (libc's `wcwidth` has the full
one). A word erase is built on it, so takes UTF-8 words whole. Without
`IUTF8`, an erase takes a byte, as before.

`IUTF8` is on by default (the kernel's defaults, `getty`'s, and libc's
`TTYDEF_IFLAG`): Belka's only multibyte encoding is UTF-8, and ASCII
is the same either way. `stty` knows `iutf8` (a Belka change to
NetBSD's). libc's `<sys/ttydefaults.h>` had musl's defaults, 7 bits
with parity and `ISTRIP`, which `stty sane` set, stripping the top bit
of every byte typed; they are now the kernel's own. Dropbear passes a
client's `IUTF8` on, as its source already looks for the flag.

**adjtime** (138, SVR4's) slews the time of day instead of stepping it:
the kernel moves `boottime_ns` by at most 5 microseconds a tick, 500
parts per million, towards the correction asked for, so the clock
never jumps and never runs backwards across a tick. The correction
replaces any left of an earlier one, which is given back (to the
microsecond); a zero delta ends slewing, and so does setting the time.
Only the superuser may slew; a correction over a day is refused as a
mistake. `CLOCK_MONOTONIC` is not slewed. libc's `adjtime` is declared
in `<sys/time.h>`.

Within a tick a reader just before it and one just after can see the
time of day go back by up to the 5 microseconds a backward slew takes
at the tick; the real-time clock is written when the time is next set,
not as it is slewed.

`ntpdate` now slews an offset under half a second, as the classic one
does, and steps a larger one; `-b` always steps and `-B` always slews
(30 seconds takes about 17 hours).

Tested by ptytest (erases by character, by columns, a combining mark,
a stray continuation byte, a word, and without `IUTF8` by byte),
ntptest (adjtime's errors and permission, a slew forward and back
measured against `CLOCK_MONOTONIC`, what is left, cancelled by a zero
delta and by a step; ntpdate slewing, `-B` and `-b`), and utiltest's
check of `stty iutf8` and `stty sane`.

## waitid, fdatasync and memory locking (2026-12-23)

**waitid** is the kernel's `waitsys` (107), which already reported
through a `siginfo_t`; libc puts mlibc's id types into the kernel's
numbering. It waits by process, process group or for any child, as
POSIX has it; the other id types are refused (`EINVAL`). With `WNOHANG`
and nothing to report, `si_pid` and `si_signo` are 0.

**fdatasync** is `fsync`: the kernel writes a file's data and its inode
together, and POSIX allows the one to be the other.

**Memory locking.** mlock, munlock, mlockall and munlockall go through
System V's `memcntl` (131): `MC_LOCK` and `MC_UNLOCK` for a range,
`MC_LOCKAS` (with `MCL_CURRENT` and `MCL_FUTURE`) and `MC_UNLOCKAS` for
the address space; libc has `memcntl` itself too. `MC_SYNC` and
`MC_ADVISE`, and `attr` and `mask`, which select segments by type in
System V, are not done (`EINVAL`).

- A segment is locked as a whole (`so_lock`, a new segment operation):
  `as_lock` splits segments at a range's ends, as `mprotect` does. The
  vnode driver marks it (`SVD_LOCKED`), maps its pages again, and faults
  every one in (as the segment's access allows; a segment with none has
  nothing faulted, and a page past a file's end is left out). Device
  segments have nothing to lock.
- Every translation of a locked segment carries `HAT_LOCK`, a software
  bit of the page table entry (`PTE_LOCKED`, bit 9). `hat_pageunload`
  will not take one: the pager passes the page by, and a file system
  writing a page back finds it still mapped, writes it, and leaves it
  dirty to be written again (XFS's writeback did that already for
  mappings it could not take), so a write through the mapping is never
  lost.
- `mprotect` of a locked segment maps its pages again at once. A
  locked heap's growth is locked too, or `brk` fails.
- `MCL_FUTURE` locks each new mapping (`as_newseg`, in `as_map` and its
  kin); one that would pass the limit is refused with `EAGAIN`.
- fork's copy is not locked; exec's new address space is not.

Locking is the superuser's, or within the caller's new
`RLIMIT_MEMLOCK` (8), 64 KB by default, soft and hard, counted over the
address space's locked segments: past it `ENOMEM`, at a limit of 0
`EPERM`. mksh's `ulimit -l`, zsh's (its configuration now says it has
it) and tcsh's `limit memorylocked` show it.

Tested by `mlocktest` (waitid's cases and errors; fdatasync; locking
as the superuser and another user, its limit, fork, MCL_FUTURE, and a
locked shared mapping written back by msync twice, once by hand on an
XFS disk, where the root of the test image cannot map files shared and
writable), and utiltest's `ulimit -l`. That the pager passes a locked
page by under memory pressure is not measured: nothing outside the
kernel says which pages are resident (no `mincore`, `pr_rssize` 0).

Not yet: a locked segment made inaccessible (`PROT_NONE`) has no
translations, so its anonymous pages can be paged out until access is
given back; `MC_SYNC` and `MC_ADVISE`. (`mincore` came the same day, in
the next section.)

## getcwd, O_DSYNC, fadvise, fallocate, mincore, aio cancellation (2026-12-23)

The small pieces left from the kernel review.

- `getcwd` is a kernel call now, Belka's 285. `vn_path` climbs from
  the current directory by `..`, and at a mounted root to the directory
  it covers, finding each directory's name in its parent, all as the
  kernel; so it works under a directory that can be searched but not
  read, where the C library's walk up `../..` failed. It names the
  directory from the process's root: `ENOENT` for one outside it (after
  `chroot` without `chdir`) or removed, `ERANGE` when the buffer is
  short. `vfs_mntpath`, which named a chroot's root for the mount
  table, is built on it.
- `O_DSYNC` and `O_RSYNC` have values of their own, `0x40` and
  `0x8000`, as later System V releases gave them, where libc had made
  both `O_SYNC`. `O_DSYNC` writes as `O_SYNC` does: the file systems
  write a file's data and inode together. `O_RSYNC` is kept and shown
  by `F_GETFL`; a read is served through the cache from what was
  written, so it asks nothing more. `F_SETFL` changes all three.
- `posix_fadvise` checks its advice and descriptor (`ESPIPE` for a
  pipe or socket) and does nothing more, which POSIX allows.
- `posix_fallocate` is the C library's: zeros past the end of the
  file, and where the file has holes (fewer blocks than bytes), each
  block's first byte written back over itself so that the file system
  gives the block storage. A write to that byte by another process
  between the read and the write back is lost. `EBADF` for a
  descriptor not open to write, `ENODEV` for anything but a regular
  file.
- `mincore` is Belka's 286: a page counts as in memory when this
  process has it mapped. A page in the page cache but not mapped here
  counts as out; touching it faults, though it does not wait for the
  disk. mlibc declared `mincore` only under its Linux option; it is
  System V's too, so it is declared and built always.
- `aio_cancel` cancels queued requests: they are done with
  `ECANCELED`, and their signals sent. The running one is not
  (`AIO_NOTCANCELED`), since the worker is part way through it.
- `lio_listio` queues each entry as `aio_read` or `aio_write` would.
  `LIO_WAIT` waits for them all (`EINTR` if a signal comes first);
  `LIO_NOWAIT` sends `sevp`'s signal when the last is done, counted in
  one of 16 groups. An entry that cannot be queued makes the call fail
  with `EIO` (`EAGAIN` when every failure was for want of room) and
  gives its own error to `aio_error`. At most 64 entries, the number
  of request slots. `SIGEV_THREAD` is still refused, so the whole
  POSIX AIO option is still not claimed.

Tested by `misctest` (getcwd as root and as another user under an
unreadable directory, across the `/tmp` mount, under chroot, removed,
and short of room; the three sync flags through `open` and `F_SETFL`;
fadvise's cases; fallocate on a new and a sparse file, past the end,
and its errors; mincore on touched and untouched pages, a part page,
and its errors; cancelling queued, running and finished requests,
behind a 32 MB `O_DSYNC` write that keeps the worker busy; lio_listio
waiting, not waiting with a signal, and with a bad entry), and
utiltest's `pwd` as another user under an unreadable directory.

Not yet: `SIGEV_THREAD` for aio and lio_listio; `aio_cancel` of a
running request; `mincore` reporting cached pages not mapped here.

## Virtio rng, console and input; PS/2 mouse; igb (2026-12-23)

- **virtio-rng** (`dev/virtio/viorng.c`) feeds the entropy pool
  (`rnd_add`) from a kernel thread: 64 bytes at a time, every half
  second for the first eight buffers, then once a minute. It can be
  detached, so that `pcitest` can still claim the function from user
  mode; the claim's end attaches it again.
- **virtio-input** (`dev/virtio/vioinput.c`) is an evdev device
  (`/dev/input/eventN`) built from what the device's configuration
  says: its name, IDs (bus `BUS_VIRTUAL` when it gives none), event
  types, keys, axes and properties. Events are passed to evdev in the
  queue's completion, a `SYN_REPORT` ending each report. The status
  queue (LEDs) is not used. A virtio keyboard does not type on the
  console: like a USB keyboard on a framebuffer, it is for programs
  that read `/dev/input`.
- **virtio-console** (`dev/virtio/viocon.c`) is a terminal, the first
  that is neither the console nor a pseudo-terminal: `/dev/vcon0`, one
  port, no multiport feature. Its window size comes from the device
  when it offers one. Such terminals are named in a small registry
  (`kern/tty_dev.c`, `ttydev_register`), which devfs lists at its
  root, under major 25; a driver of another serial device can use
  the same.
- **The PS/2 mouse** (`dev/ic/pckbd.c`) is the keyboard controller's
  auxiliary port, on IRQ 12, which pckbd used to turn off. It is reset,
  asked for the wheel (the 200, 100, 80 rate sequence; ID 3 then) and
  set to 100 reports a second, then is an evdev device: buttons, X and
  Y (Y turned to grow downwards), and the wheel. A report with an
  overflow bit set gives its buttons but no motion; a byte out of step
  (bit 3 of a report's first byte clear) starts the report again.
  Both IRQs run the same handler under one lock, since the two share
  the controller's output buffer. pckbd's self-test feeds the packet
  decoder reports by hand.
- **igb** parts (the 82575, 82576, I350, I210 and I211) are driven by
  e1000g: their queue 0 has the older parts' ring registers at the
  same offsets, from 0xc000 and 0xe000 rather than 0x2800 and 0x3800
  (the 82575 answers at both; QEMU's 82576 only at the new ones), and
  the receive and transmit delay timers are not written. Frames are
  received into advanced one-buffer descriptors (`SRRCTL`): the
  status and length are written back where the buffer's address was,
  so the address is given again with each descriptor returned. QEMU's
  82576 writes that format back even when asked for legacy ones.
  Frames are sent from legacy descriptors. Each queue is started by
  its enable bit in `RXDCTL` and `TXDCTL`, and interrupts are MSI or
  INTx with the legacy causes rather than the parts' own MSI-X. The internal
  PHY is told to negotiate again at attach: QEMU's 82576 comes out of
  reset with negotiation unfinished, and its link never came up. Written from
  Intel's 82576 datasheet. Tested on QEMU's `igb` (an 82576); the
  I210, I211 and I350 are listed by their IDs, untested.
- The test boot gains an `igb` NIC on the Ethernet hub (`ethertest`
  covers it as `e1000g2`), a virtio keyboard and tablet, and a virtio
  console. `inputtest` accepts PS/2 and virtio devices as well as USB.
- **MSI destinations.** A vector not pinned to a CPU now goes to the
  CPU with fewest MSI vectors, round robin only breaking ties. Plain
  round robin left lasting gaps where devices detached and attached
  again (the self-test reattaches PCI functions), and with the new
  devices the self-test's evenness check (a spread of one at most)
  saw two.
- QEMU (11.0) aborts when `input-send-event` names a device under
  `-display none` with its default text consoles; testing by hand with
  injected events needs `-nodefaults`, a VGA device, and the virtio
  input devices bound to it (`display=`).

## rge: the Realtek RTL8168/8111 (2026-12-23)

- `rge` (`sys/dev/pci/rge.c`, the name Solaris gave its driver of these
  parts) drives Realtek's PCI Express gigabit controllers from the
  8168G on: the 8168G, 8168GU, 8168EP, 8168H, 8168FP and 8411B, which
  come up alike. Older ones (8168B to 8168F) and the 2.5 Gb/s 8125 are
  refused by their revision (TCR's), with it printed; they need more
  per-revision setup. Each unit is `/dev/rgeN`, a DLPI provider through
  `net/dlether.c`, major 26.
- Written from Realtek's register layout, with OpenBSD's re(4) and
  rgephy(4) (BSD and ISC licences) as the reference for the order
  these parts are brought up in; no code is taken from either.
- Descriptors are the C+ mode's (16 bytes, an own bit, end-of-ring on
  the last), 128 to a ring, each with a 2048-byte buffer; frames are
  copied in and out, as by e1000g. A frame in more than one buffer is
  dropped; the receive length limit is set to a buffer's size.
- The PHY is inside the controller and reached through PHYAR. It is
  woken, reset, and told to negotiate 10, 100 and 1000 Mb/s, as
  rgephy(4) does for these parts. The link comes from PHYSTATUS when
  the device says it changed.
- MSI where it can be had, the device told so in CONFIG2; else INTx.
  The PCI Express link's power savings (ASPM, clock power management)
  are turned off, which these parts are known to want.
- The group filter is the 64-bit hash (the top 6 bits of the address's
  big-endian CRC-32), its two words swapped as the PCI Express parts
  take them.
- **Not tested.** QEMU has no model of these parts. It is written for
  an RTL8168H (PCI revision 0x15) that a machine here has; booting with
  `rge_report` on the kernel's command line prints the chip's and the
  PHY's registers at attach, and the counters and state every 15
  seconds for two minutes after.

## USB Attached SCSI, USB serial ports, CDC-ECM Ethernet (2026-12-24)

- **Bulk streams in xhci.** A bulk endpoint can be opened with streams
  (`usb_bulk_open_stream`): the smallest linear stream array
  (MaxPStreams 1, four contexts), with its transfers on stream 1. The
  doorbell names the stream, and so does Set TR Dequeue after a stall
  or timeout. A controller whose MaxPSASize is 0 has none, and such an
  endpoint is refused. Bulk transfers can also be split in two
  (`usb_bulk_start`, `usb_bulk_finish`), so that one thread has
  transfers out on several endpoints at once; `usb_bulk_xfer` is the
  two together.
- **UAS** is in umass.c, beside bulk-only, sharing its SCSI disk code
  (the disk is still `ud`). The interface's setting 0 is what the
  driver is offered; if a later setting of the same interface is UAS
  (protocol 0x62), it is selected and used instead. Its four pipes come
  from their Pipe Usage descriptors. One command is out at a time,
  always tag 1: at SuperSpeed the status and data transfers are queued
  on stream 1 before the command IU is sent; below it, the device's
  read or write ready IU asks for the data stage. The sense IU gives
  the status and the sense data, so REQUEST SENSE is not sent. Anything
  wrong clears the four pipes and the command is tried again, as
  bulk-only does; task management IUs are not used. The stream path is
  tested with QEMU's `usb-uas`; the path below SuperSpeed is not, as
  QEMU puts that device on a SuperSpeed port.
- **USB serial ports** (`ucom.c`): CDC-ACM and FTDI's FT232 family
  (FT232, FT2232, FT4232, FT232H, FT-X), as terminals `/dev/ttyU0` on
  through the drivers' terminal registry. Terminals got a `t_param`
  hook, called when the modes change, so the driver sets speed, size,
  parity and stop bits; DTR and RTS are raised at attach and dropped by
  B0. A terminal cannot be taken away, so an unplugged port's terminal
  is hung up and kept, and the next port plugged in takes it over.
  FTDI is tested with QEMU's `usb-serial` both ways; CDC-ACM is not
  tested, as QEMU has no such device.
- **Speeds stopped at 38400** here; see "Terminal speeds past 38400"
  below.
- **CDC-ECM** (`uecm.c`): `/dev/uecm0` on, a dlether interface like the
  PCI drivers'. The station address is the Ethernet Networking
  descriptor's string. The packet filter takes the station's frames,
  broadcasts and every group (there is no `de_multi`; the provider
  filters), and every frame when a stream is promiscuous. A frame whose
  length is a whole number of packets is followed by a zero-length
  transfer. The link comes from the interrupt endpoint's notification,
  said only when it changes, as QEMU's device repeats it. An unplugged
  interface still open by a stream is kept, dropping what is sent, and
  the next ECM device takes it over. It passes ethertest with QEMU's
  `usb-net`.
- **Configurations.** A device whose first configuration has RNDIS
  (which nothing here drives, and which looks like CDC-ACM with
  protocol 0xff) is set to its first configuration without it; QEMU's
  `usb-net` and many phones and gadgets put CDC-ECM second.
- **Testing.** The self-test boot's xHCI now has eight ports of each
  kind, for a `usb-uas` disk (ud1, in the disk tests), `usb-net` on
  the network hub (in ethertest) and `usb-serial` on a pipe character
  device. ucomtest reads what the test runner writes to the pipe and
  answers; the runner keeps the answer for the Makefile to check.
  `qemu-test.sh` gained `@path data` actions and `QEMU_CAPTURE` for
  that.
- Not done: ASIX AX88179 and Realtek RTL8152/8153 Ethernet (their own
  protocols, and the most common dongles), CDC-NCM, PL2303 and CP210x
  serial, and the ACM's serial state notifications (carrier).

## Terminal speeds past 38400 (2026-12-24)

Belka's termios had System V's sixteen speeds, B0 to B38400, in the
four `CBAUD` bits of `c_cflag`, and USB serial devices mostly want
115200 or more.

- **Encoding.** Speeds 16 to 31 are kept as SVR4 kept them: a new
  `CBAUDEXT` bit (010000000) and the code's low four bits in `CBAUD`.
  `CIBAUDEXT` (020000000) is defined beside it for an input speed, as
  `CIBAUD` is, but Belka's input speed is still its output speed. The
  kernel's `TERMIOS_SPEED(cflag)` gives the code.
- **Codes.** B57600 16, B76800 17, B115200 18, B153600 19, B230400 20,
  B307200 21, B460800 22, B921600 23, B1000000 24, B1152000 25,
  B1500000 26, B2000000 27, B2500000 28, B3000000 29, B3500000 30,
  B4000000 31. mlibc's header had Linux's values (`0010001` and up),
  which the kernel and `cfsetospeed` refused; on Belka it now has these.
  B500000 and B576000 are gone, as no code was spare for them.
- **libc.** mlibc is compiled by the host's g++, which does not define
  `__belka__`, so Belka's termios ABI header defines
  `__MLIBC_SVR4_SPEEDS` and the speed list and `cf*speed` test that.
  `cfsetospeed` takes codes up to B4000000 and sets or clears
  `CBAUDEXT`; `cfgetospeed` puts the code back together.
- **Users.** `ucom` maps all 32 codes to bits per second; the FT232's
  divisor already went to 3 Mbaud. `stty` takes and prints the new
  speeds, and `getty` keeps `CBAUDEXT` with the speed. tcsh lists only
  speeds to 38400 by name, which is display only.
- **TCGETA.** The old `struct termio` has 16-bit flags and cannot hold
  `CBAUDEXT`; a speed past 38400 read through it shows as its low four
  bits, as on SVR4.
- **Testing.** ttytest sets and reads back B115200 and B4000000 and
  refuses code 32; ucomtest runs its port at 115200; utiltest's `stty
  speed` sets 115200, 921600 and 38400 on the console.

## DMA loads in page lists; virtio without the IOMMU (2026-12-25)

A benchmark in a 4-processor QEMU/KVM guest (the self-test machine,
with QEMU's emulated VT-d) found the devices paced by IOMMU
invalidations, not by data. QEMU's VT-d sets caching mode, so every
`pci_dma_load` is followed by an IOTLB invalidation, and every unload
that frees a page by another; each is a trap to QEMU. Drivers loaded
page by page: NVMe twice per 4 KB page, virtio-net twice per frame.

- **Page lists.** `pci_dma_load_pages` and `pci_dma_unload_pages` take
  a list of pages (each address's page): one domain lock and at most
  one invalidation per list, page-selective for a single page and
  domain-wide otherwise. `pci_dma_load` and `pci_dma_unload` share
  their per-page code. The IOMMU self-test checks the list calls'
  counts.
- **NVMe** keeps each request's pages in the request, loads them as
  one list once the PRPs are built, and unloads the same list at
  completion, without walking the buffer again. Commands go to 256 KB
  (64 list entries), within the controller's MDTS.
- **Virtio.** A virtio device that has not negotiated
  `VIRTIO_F_ACCESS_PLATFORM` (bit 33) uses physical addresses and
  never goes through the IOMMU, so its buffers are no longer loaded
  for it. `virtio_negotiate` now takes `VIRTIO_F_ACCESS_PLATFORM`
  whenever a device offers it, as the specification requires of a
  driver; such a device's buffers are loaded as before.

Results (MB/s, before and after), 1 MB transfers through the raw disk
nodes and 64 KB TCP writes; the other end of TCP is QEMU's user-mode
network unless said:

| | Before | After |
|---|---|---|
| virtio-blk read | 255 | 1230 |
| NVMe read | 220 | 530 (CPU 82% to 45%) |
| TCP send / receive | 35 / 57 | 123 / 108 |
| TCP Belka to Belka, send / receive | 27 / 23 | 85 / 122 |
| ext2 file write | 83 | 141 |

Belka to Belka is two guests joined by QEMU's `socket` network back
end. TCP over loopback (about 156 MB/s at 85% CPU) involves no device
and is unchanged. Still to do: the raw disk node copies through a 64 KB
buffer and every block request waits for the one before it (queue
depth 1); on hardware without caching mode, unloads still invalidate
once per request.

## TCP over loopback takes 16 KB segments (2026-12-25)

TCP offered and took an Ethernet's MSS (1460, or 1220 over IPv6) on
every connection, though the loopback interface's MTU is 65535: a
loopback stream was cut into 1460-byte segments, each paying the
per-segment cost through TCP, IP and STREAMS.

A connection whose peer is a loopback address (127/8, or `::1`) now
offers and takes an MSS of 16344, a 16 KB datagram. That is a quarter of
the default 64 KB send buffer, so four segments are in flight and the
receiver's ACK still comes every second segment; a full 64 KB segment
would leave one in flight, held up by the delayed ACK each time. The
MSS sent in the SYN, the one taken from the peer's, and the window
update's two-segment threshold use it. IP's route table is not looked
at: it is IP's, under IP's syncq. Other interfaces keep the Ethernet
value, jumbo frames included.

TCP over loopback with 64 KB writes went from about 156 MB/s (85% of
a processor) to about 1360 MB/s in the 4-processor QEMU/KVM guest;
100-byte writes still stream (88 MB/s). tcptest checks the MSS both
ends of a loopback connection see.

## Block transfers started and left (2026-12-25)

Every block request was waited for before the next was made: a caller
asked for a range, blkdev_read() or blkdev_write() cut it into the
disk's request size, and each piece went to the driver and was slept
on. A disk saw one request at a time, however deep its queue.

A transfer is now a `struct buf` given to blkdev_strategy(), which
returns once it has started; the driver ends it with biodone().
blkdev_strategy() checks the range, maps a partition's sectors onto
its disk (bd_start, walked up to the disk), and splits a transfer
larger than the disk's limit into pieces, each a raw buffer
(getrbuf()), all started before any is waited for. A count in the
whole transfer, holding one extra until the last piece is started,
ends it when its last piece ends, with the first error. A driver with
a strategy routine (bo_strategy) has every piece in flight at once; a
driver without one (AHCI, USB mass storage, the self-test's disks) is
called synchronously for each piece, as before. blkdev_read() and
blkdev_write() are a transfer waited for (biowait()), traced as one.

biodone() may be called with the driver's own locks held (virtio's
vq_lock, NVMe's queue locks), so it does no more than a spin lock's
worth: it ends a piece in its whole transfer with atomics, wakes a
waiter, or puts a transfer that has a b_iodone routine on a list for
the biodone thread, which calls it in order. b_resid is the whole
count when a transfer fails.

virtio-blk puts a started transfer on its queue and returns; the
queue's interrupt thread ends it. A device that takes one data
descriptor still bounces a buffer crossing a page, waited for. NVMe
starts the command and returns. Its completion handler marks each
completion under the completion lock and, the lock let go, finishes
the requests: timeout cancelled, pages unloaded, command identifier
freed, biodone(). A timeout hands the request to the controller's
recovery thread, which resets the controller (unless a reset came
since the request was sent) and finishes it with ETIMEDOUT; a reset
finishes the requests it failed with EIO once it is over. Flushes are
transfers waited for.

The raw disk node now moves 1 MB per transfer through its kernel
buffer, rather than 64 KB, so one reader or writer has several of the
disk's requests in flight. The user's pages are not handed to the
driver: the copy costs little next to the device, and pinning a user
range is a separate piece of work.

In the 4-processor QEMU/KVM guest with 1 MB reads and writes:

| Raw device | Before (MB/s) | After (MB/s) |
|---|---|---|
| virtio-blk write | 1230 | 2620 |
| virtio-blk read | 1170 | 2350 |
| NVMe write | 560 | 1620 |
| NVMe read | 510 | 1620 |

Writes of random data with 1 MB and 3000-byte blocks read back the
same through both nodes. The self-test starts 24 transfers at once on
every kind of disk and checks each, reads one twice the disk's limit
long from an odd address, and sees a transfer past the end fail with
ENXIO and its whole count left; NVMe's lost-completion recovery runs
through the new thread.

Not yet: AHCI (NCQ) and USB mass storage are still synchronous; the
buffer cache's bawrite() still waits; XFS fills a read cluster with one
synchronous transfer through a bounce buffer, and its read-ahead is
that same transfer made larger. File reads and writes are unchanged.
(This section first gave 140 MB/s as XFS's file write speed; that was
the test image's root file system, which is ext2.)

## XFS read-ahead started and left; write batches overlapped (2026-12-25)

A sequential XFS reader now has the next two clusters read ahead
without waiting. At the end of a read() that continues a sequential
run, xfs_read() starts transfers for the pages from where the inode's
last read-ahead reached (`ra_end`) to two clusters past the reader:
whole pages below the end of the file, within one written extent, new
in the cache. Each page is entered busy and held; the transfer's
b_iodone, on the biodone thread, copies the data into the pages and
lets each go with page_unbusy_rele(), one step under the cache lock,
so that pvn_trunc() never finds a page unbusy but still held. A reader
reaching such a page waits for it, as for any busy page. Nothing else
is touched when the transfer ends: a truncation and the vnode's
teardown both wait for busy pages, so the read-ahead holds no
reference to the vnode, and the biodone thread never runs
VOP_INACTIVE. A cached first page is stepped over; the end of the
file, a hole, an unwritten extent or a shortage of memory stops it. A
reader out of sequence sets `ra_end` back. A finished read-ahead lets
its pages go last first, so that a reader waiting on the first page
wakes with the whole run settled (filled, or taken out after an
error).

A cluster is now 1 MB rather than the disk's request limit (256 KB on
virtio-blk), since blkdev_strategy() splits it into the disk's own
requests; a disk with no separate read limit keeps 64 KB.

write() keeps its promise: its data is on the device when it returns.
Within the call, write_pages() stages 256 KB batches and starts each
without waiting, up to four in flight, staging the next while the
others are written, then waits for all of them before the caller
commits. The blocks counted written stop at the first batch that
failed, as before.

On a fresh 2 GB V4 XFS disk (virtio-blk) in the 4-processor QEMU/KVM
guest, reads after a remount; typical of four runs, which spread by
about a tenth:

| XFS | Before (MB/s) | After (MB/s) |
|---|---|---|
| 1 MB writes, new file | 450 | 620 |
| 1 MB writes, overwrite | 645 | 1150 |
| 64 KB writes | 116 | 116 |
| 1 MB reads, cold | 1155 | 2000 |
| 64 KB reads, cold | 1184 | 1900 |

64 KB writes are held by the inode commit at the end of every call
(a log write, the inode's home write and flushes), which this does
not change. Random data written with 1 MB and 7777-byte blocks reads
back the same with 3333-byte and 12345-byte reads across remounts.
The self-test's page-by-page reader now sees its third page bring in
the rest of the written extent with one more request (four in all,
twenty pages), later reads and a seek within it make none, and a
read-ahead that fails leaves only the pages read on demand. test-xfs
passes: the writer's images are clean under xfs_repair with every
inode as written, and recovery survives a power cut before each of
its writes.

The test image's root file system is ext2, which writes its pages back
one 4 KB request at a time (about 113 MB/s); it has none of this.

## ext2 write-back gathered into larger requests (2026-12-25)

ext2 wrote each dirty page back with its own waited-for request, so a
flush ran at one 4 KB request at a time. Write-back
(`ext2fs_flushpages`) now takes dirty pages in the order they were
dirtied and gathers those whose blocks follow one another on disk
into one request of up to 256 KB, copied into a staging buffer. Up to
four requests are started at once; the next is gathered while they
run, and the flush waits for all of them before it returns, so fsync,
O_SYNC writes and unmount still return only with the data on disk.

The pages of a request stay busy until it is done. A page dirtied
again meanwhile waits, so a second write of the same blocks cannot
overtake the first. A failed request makes its pages dirty again for
a later pass, as a failed page did. Two cases keep the old page at a
time path: a page whose blocks are not contiguous on disk (only
possible below 4 KB blocks), and a flush whose staging buffers cannot
be had without sleeping, since the flusher may run when memory is
short. A flush of a single dirty page also writes it directly.

On a fresh 2 GB ext2 disk (virtio-blk) in the 4-processor QEMU/KVM
guest, tbench writes then fsyncs:

| ext2 | Before (MB/s) | After (MB/s) |
|---|---|---|
| 1 MB writes, 4 KB blocks | 114 | 1200–1500 |
| 64 KB writes, 4 KB blocks | 95 | 750–780 |
| 1 MB writes, 1 KB blocks | — | 500–660 |

Random data written with 1 MB and 7777-byte blocks, and a file
overwritten in place in the middle and far in, read back the same
after a remount on both block sizes, and e2fsck finds the 1 KB disk
clean.

ext2 reads were still a page at a time, about 100 MB/s; the next
section adds read-ahead.

## ext2 read-ahead (2026-12-25)

An ext2 read now starts the pages it covers as read-ahead before it
copies any of them, and a reader that carries on from where its last
read stopped also gets the next two 1 MB clusters started, from
wherever the last read-ahead reached. A read-ahead request covers
whole uncached pages below the end of the file whose blocks follow one
another on disk, up to 1 MB; it stops at a hole, at a page already
cached, or where the blocks jump (each indirect block splits a run).
The pages stay busy until the request is done, and it hands them over
last page first, so a reader waiting on the first page finds the rest
ready. It is started and left, holding no reference to the vnode:
truncation and teardown already wait for busy pages.

A read-ahead that fails, or that cannot get its memory without
sleeping, takes its pages back out of the cache, and the reader reads
them on demand and reports any error itself. A single-page read that
does not follow the last one reads only its page, as before. The
first read of a file never reads past what it asked for, so reading a
header from many large files stays cheap. Faults on mapped files
still read a page at a time.

Same disk and guest as above, after a remount:

| ext2 reads, cold | Before (MB/s) | After (MB/s) |
|---|---|---|
| 1 MB reads, 4 KB blocks | 107 | 1850–1930 |
| 64 KB reads, 4 KB blocks | 100 | 2100–2350 |
| 4 KB reads, 4 KB blocks | 97 | 580–650 |
| 1 MB reads, 1 KB blocks | — | 940 |

Files written with 1 MB and 7777-byte blocks read back the same whole,
with 3333-byte reads, and from a 12345-byte-aligned offset, on both
block sizes. The test image's root file system is ext2, so every test
run reads through this.

## virtio-net offloads (2026-12-25)

A virtio-net device behind a back end with vnet headers (tap, vhost)
offers to finish TCP and UDP checksums, to cut large TCP segments
(TSO), and to hand over checked frames and TCP segments merged up to
64 KB. In a VM, the cost is per frame, so these are most of the
network throughput there. Belka now uses them all, for IPv4 and IPv6.

**Per-message marks.** A STREAMS message gains two Belka fields,
`b_offload` and `b_mss`, on the first block of an IP datagram between
IP and an Ethernet driver. `MSGO_CKPART`: the TCP or UDP checksum
field holds only the folded pseudo-header sum, and whoever sends the
datagram on finishes it. `MSGO_CKVALID`: it came in with its checksum
known good. `MSGO_TSO`: a TCP segment larger than the path takes, to
be cut into segments of `b_mss` data bytes. The fields are on the
mblk, not the data block, so they follow the message through
`pullupmsg()` and `dupb()`, and `copyb()` copies them.

**Asking the driver.** IP learns what an interface's driver does with
a Belka DLPI primitive, `DL_OFFLOAD_REQ`, answered by
`DL_OFFLOAD_ACK` (flags for checksums and TSO over IPv4 and IPv6, and
the largest datagram it cuts). The shared Ethernet provider answers
from two fields its driver sets, `de_offload` and `de_tso_max`; a
provider that does not know the primitive answers `DL_ERROR_ACK`,
which IP takes as no offloads rather than a failed attach. IPv4 asks
as the last step of attaching an interface; IPv6 asks after its bind.

**Sending.** IP leaves a TCP or UDP checksum partial when the
datagram stays here or leaves by an interface whose driver finishes
checksums, and sums it otherwise. TCP, which does not know the
interface, may hand IP a segment of several MSS (half the send
buffer, at most 65000 bytes, in whole segments), marked for TSO. At
the edge, where the interface is known, IP sends it whole if the
driver cuts segments, or cuts it itself (`in_segment()`, in
`netinet/in_offload.c`): it copies the IP and TCP headers for each
piece, shares the data blocks, gives each its length, sequence
number, IPv4 identifier and checksum, and keeps FIN and PSH for the
last piece and CWR for the first, as a device does. A partial checksum
is finished at the same place if the driver will not, or if the
datagram is to be fragmented. Delivered here, a partial checksum
counts as checked: the datagram never left memory. Over loopback TCP
does not use TSO, its segments being 16 KB already, nor does a
retransmission of one segment. A tail of less than a segment waits
for the next turn, so Nagle's rule sees the same segments as before.

**Receiving.** A checked frame skips the TCP and UDP checksum
(and the packet filter's check on segments that open or close a
flow). A merged TCP segment goes up as one datagram of up to 64 KB;
IPv6 takes one larger than the link's MTU only when marked so. TCP
acknowledges a segment of two MSS or more at once, rather than waiting
for a second one. With forwarding on, a merged segment that leaves by
another interface is cut to fit there instead of drawing "fragmentation
needed".

**The virtio driver.** vionet asks for `CSUM`, `HOST_TSO4/6` and
`GUEST_CSUM`, and, when the device offers merged receive buffers,
`MRG_RXBUF` and `GUEST_TSO4/6` (merged segments come only into those).
Receive buffers are now a page each, as many as the ring holds; a
frame spread over several is gathered as `dlether_inputv()` copies it
up. A TSO frame's headers go in the transmit buffer and its data blocks
are mapped as they are, as a chain of descriptors
(`vq_trysubmit_chain()`); a chain with external or too many blocks is
copied into one block first. The attach line says what the device
gave: "checksums, TSO, large receive".

The other Ethernet drivers have none of this; IP finishes checksums
and cuts segments for them, so they see what they saw before. QEMU's
user and socket back ends offer no offloads, so the test suites run
the same paths they did.

Two Belka VMs (4 processors each) and a Linux endpoint on taps with
vnet headers, bridged in an unprivileged network namespace on the
build host; tbench, 1 GB (IPv4) or 512 MB (IPv6) per run, the same
rig on both kernels:

| | Before (MB/s) | After (MB/s) |
|---|---|---|
| IPv4, Belka to Belka | 131 | 380 |
| IPv4, Belka to Linux | 156 | 630–680 |
| IPv4, Linux to Belka | 104 | 1190–1230 |
| IPv6, Belka to Belka | 91 | 350 |
| IPv6, Belka to Linux | 101 | 605 |
| IPv6, Linux to Belka | 70 | 1240 |

Streams carrying bytes that depend on their offset, checked by the
reader, arrived with no bad byte in every direction, between the two
Belkas and between Belka and Linux, over both families. Belka to
Belka is held at about 380 MB/s by its 64 KB default send and receive
buffers, not by the frames.

Not done: no test in the suites exercises these paths, since that
needs a tap back end; UDP segmentation; and the other drivers'
hardware offloads (e1000g and igb have checksum offload, the I350
TSO).

## AHCI transfers without waiting (2026-12-26)

AHCI already queued commands (NCQ, up to 32 slots), but each read or
write waited for its own command, so the block layer, calling it
synchronously, kept one command out per caller and one in all for a
single stream. It now has a strategy routine, as virtio-blk and NVMe
do: a slot is taken, the command built and issued, and the caller goes
on. The interrupt finishes every slot the HBA has let go of, its lock
released first: pages unloaded, slot freed, `biodone()`. Disks without
NCQ go through the same routine with their one slot.

**Errors and timeouts.** A transfer whose command timed out, or was
in flight when the port reported an error, goes to the port's recovery
thread, which recovers the port (stopped, everything in flight failed,
COMRESET, started) unless a recovery has come since the command went
out, and only then finishes the transfer, so the HBA no longer has its
buffer. A flush still waits for its command, runs alone on an idle
port, and recovers the port itself if its own command goes wrong.

Two orderings matter. A slot is taken before the queue lock, never
while holding it: slots come back through recoveries, which take that
lock exclusive, so waiting for a slot under it could wait forever. And
a flush waiting for the port to drain recovers the port itself when a
recovery is wanted, since commands that went wrong will not drain
until one has run, and it holds the lock the recovery thread needs.

**Larger commands.** A command table now has 72 PRDs, and the limit
per command is 256 KB (was 64 KB). Pages are loaded for the IOMMU as one
list per command (`pci_dma_load_pages`), as NVMe's are.

QEMU's AHCI disk (`ide-hd` on q35's controller, NCQ 32 deep), raw
device, one stream:

| | Before (MB/s) | After (MB/s) |
|---|---|---|
| 1 MB writes / reads | 184 / 186 | 1390 / 1530 |
| 64 KB writes / reads | 189 / 186 | 383 / 372 |
| 4 KB reads | 30 | 30 |

Three streams at once (1 MB, 64 KB, 4 KB reads) went from 104, 102
and 22 MB/s to 1155, 271 and 26. 4 KB reads are one waited-for command
each, either way. Random data written in 1 MB and 7777-byte pieces read
back the same in 1 MB and 3000-byte pieces.

A new self-test loses four completions among 24 transfers in flight,
on NVMe and on AHCI: one in a first half, three in a second half
started half a second later. The first times out, its reset fails the
three still waiting, and the other twenty end with their data.

Not done: NCQ's own error recovery (READ LOG EXT for the failed tag,
so that one bad sector does not fail every queued command); a port
multiplier; TRIM.

## Mapped-file faults in clusters (2026-12-26)

A program reading a mapped file took a fault for every page, and each
fault on a page not cached read that page alone, a 4 KB request
waited for. Mapped reads ran at about 100 MB/s while `read()` of the
same file ran at 2 GB/s. Two changes, one in each layer:

**Reading around a fault.** ext2's and XFS's `VOP_GETPAGE` now answer
a cached page at once (`page_lookup_nowait()`, a new page-cache call
that takes a hold only on a page cached and not busy, and never
waits). For one not cached they start the aligned 16 pages (64 KB)
around it as one request, through the read-ahead each already has, and
wait for that page only. A fault in the window just after the last
fault's is taken as a sequential walk and also gets the next clusters
read ahead, as a sequential `read()` does. dosfs is unchanged.

**Mapping around a fault.** After a read or execute fault on a file
page, segvn maps the other pages of the aligned 16-page window (within
the segment) that are cached and not busy, where nothing is mapped and
no anon stands in for the file. They are mapped read-only whatever the
segment allows, so a later write still faults: a private mapping
copies the page as before, and a shared one marks it dirty. Each
mapping holds its page, as any mapping of a file page does. File pages
are not the pager's, so a mapped page stays until it is unmapped; the
window is kept small (64 KB, as other systems do) so that a program
touching scattered pages does not hold much more than it uses. Write
faults and locked segments (mlock, which maps everything) do not map
around.

**Counting faults.** getrusage now reports page faults: each fault
resolved for a process counts, and one that read its page from a file
or from swap is a major fault (`ru_majflt`), the rest minor
(`ru_minflt`). Children's are added when they are reaped.

A 512 MB file on a fresh disk in the VM, mapped and touched a byte per
page after a remount (cold) and again (warm):

| | Before (MB/s) | After (MB/s) | Faults after |
|---|---|---|---|
| ext2, cold | 98 | 1405 | 8996 |
| ext2, warm | 4440 | 8960 | 8193 |
| XFS, cold | 98 | 1485 | 9131 |
| XFS, warm | 4410 | 8200 | 8193 |

One fault in sixteen pages, where there was one per page (131072).
Touching one page per megabyte, cold, now reads 64 KB per fault rather
than 4 KB: 0.05 s against 0.03 s for 512 faults. Starting a program
(300 runs of zsh from the same disk, warm) took the same 0.72 s before
and after; its time goes elsewhere. A mapping compared byte for byte
with `read()` of a 48 MB random file matched, cold and warm. misctest
walks a cached 256-page file in 17 faults, none major, and checks that
a private write to a page mapped around another fault leaves the file
alone, and that a shared one (in tmpfs) reaches it.

ext2 still has no shared writable mappings (`VFS_MAPWRITE`); only XFS
and tmpfs do. (Since added:
[Shared writable mappings on ext2](#shared-writable-mappings-on-ext2-2026-12-26).)

## e1000g and igb offloads (2026-12-26)

e1000g (the 8254x, 82574, I219, and the igb parts: 82575, 82576, I350,
I210, I211) now takes the offloads the virtio-net work added to IP and
dlether (`DL_OFFLOAD_REQ`, "virtio-net offloads" above). It sends
through `de_output_msg`, still copying each frame into its slots'
2 KB buffers, so a large segment takes as many slots as it needs; a
frame's slots are reclaimed together once its last is written back.
The rings grew to 256 descriptors (a page each).

- **Transmit checksums.** A TCP checksum IP left partial is finished by
  the device after a context descriptor: the TCP/IP context and an
  extended data descriptor (TXSM) on the 8254x, 82574 and I219, the
  advanced ones on the igb parts. The legacy descriptor's own checksum
  fields (CSS, CSO) were tried first and dropped: QEMU's e1000 and igb
  ignore them, and the SYN went out with its seed unfinished. A UDP
  checksum is finished in the driver, since the device would send a
  zero sum as zero where UDP needs 0xffff.
- **TSO.** On the 8254x and 82574, the TCP/IP context descriptor and
  extended data descriptors; on the igb parts the advanced ones. The
  driver seeds the TCP checksum with the pseudo-header sum without the
  length, as the datasheets ask, and zeroes the IPv4 header checksum;
  the device fills in each segment's lengths, identifier and sums.
  IPv4 on all of these, IPv6 on the 82574 and igb parts. Not on the
  I219, whose TSO has errata and was not tried.
- **Receive checksums.** RXCSUM has the device check TCP and UDP
  checksums; a frame it checked and found right goes up marked
  (`MSGO_CKVALID`), from the legacy descriptor's status (TCPCS/UDPCS,
  no IXSM, no TCPE) or the advanced one's (L4I without L4E).

While at it: igb's receive error bit was wrong. `E1000_ADV_RXE` was bit
29 of the status and error word, which is the TCP/UDP checksum error
(L4E); the frame error is bit 31.

Two Belka VMs and a Linux end on taps with vnet headers (the rig of
"virtio-net offloads"), each NIC model on the kernel before and after;
MB/s, every patterned stream checked with no bad byte:

| | Before | After |
|---|---|---|
| igb (82576), IPv4, Belka to Linux | 42 | 309 |
| igb, IPv4, Belka to Belka | 43 | 66 |
| igb, IPv6, Belka to Linux | 31 | 266 |
| igb, IPv6, Belka to Belka | 32 | 55 |
| e1000e (82574), IPv4, Belka to Linux | 41 | 305 |
| e1000e, IPv4, Belka to Belka | 41 | 62 |
| e1000e, IPv6, Belka to Linux | 31 | 266 |
| e1000 (82540), IPv4, Belka to Linux | 29 | 112 |
| e1000, IPv4, Belka to Belka | 27 | 46 |
| e1000, IPv6, Belka to Linux | 24 | 23 |

Receiving stays where it was (Linux to Belka 60 to 72 MB/s on all
three), held by copying each frame out of its buffer and one interrupt
per batch; Belka to Belka is held by the receiving end. QEMU's e1000
cuts TSO segments itself, so its gain is smaller, and its IPv6, which
has no TSO here, is unchanged (with more CPU time in the sender).

Not tried on real hardware: the 82574 and 8254x paths are QEMU's e1000e
and e1000, the igb ones QEMU's 82576.

## NCQ error recovery (2026-12-26)

An error on one queued command used to fail every command out on the
port and reset its link (COMRESET). Now a task file error while only
queued transfers are out is recovered without a reset
(`ap_ncq_recover`, in the port's recovery thread, or by a flush
waiting for the port to drain), from the AHCI and ATA specifications:

1. The commands no longer in PxSACT or PxCI finished before the error,
   and are ended as done. The handler leaves the port alone meanwhile
   (`ap_inrec`).
2. The port is stopped and started again: no COMRESET, unless the
   device stays busy.
3. READ LOG EXT reads the NCQ Command Error log (log 10h), which also
   lets an NCQ device take commands again. It names the failed tag:
   that command alone fails (EIO), and the others, which the device
   dropped, are issued again in their slots as they were built.
4. With no log, each command out is tried again alone, polled. One
   that fails again fails, and the port is started again after it.
   IDENTIFY DEVICE is run after each restart, so the device's status
   no longer holds the error.

Anything else falls back to the old recovery: an error not for a queued
command, the HBA's own errors, a timeout, or the device staying busy.
With NCQ the port keeps its last slot for these commands, so queues
are one shallower (31 on QEMU).

QEMU's disk has no NCQ error log: it aborts READ LOG EXT and READ LOG
DMA EXT for every log. So only step 4 has been tried. The log path
follows the specifications and waits for real disks. The self-test
sends one of 24 queued reads past the end of the disk (`blkdev_badlba`)
and expects that one to fail, the other 23 to read right, and no reset
(the new `bd_resets` count). In three runs it passed, once with two
commands still out to try again.

## Receive coalescing for e1000g (2026-12-26)

e1000g and igb received at 55–72 MB/s on QEMU whatever the socket
buffer (32 KB to 512 KB gave the same), with the reading process at
under half a processor. The profiling kernel showed why: with an ACK
for every second 1500-byte frame, 185,000 ACKs for 512 MB, and each
ACK ending with a write to the transmit tail register, which on QEMU's
e1000e is a trap that sends the frame then and there, about 27 µs
each: 4.9 s of a 7.45 s run. Interrupt throttling and holding the tail
write until the end of a receive batch changed nothing: TCP's work,
and the write, moved to the reading process.

The fix is fewer, larger segments, as a device that merges them sends
(see [virtio-net offloads](#virtio-net-offloads-2026-12-25)).
`dlether_lro_input()` and `dlether_lro_flush()` coalesce in software,
for any driver whose device does not merge segments: within one batch,
back-to-back segments of one flow go up as one datagram of up to 64 KB
(45 segments), marked `MSGO_TSO` with the first segment's size as the
MSS, as vionet's merged segments are. A segment merges when:

- its TCP checksum was checked, by the device (`MSGO_CKVALID`) or
  else here: QEMU's 82540 checks none, and a sum over 1500 bytes
  costs far less than the ACK it saves. A wrong one goes up alone and
  unmarked, for TCP to drop;
- it is IPv4 with no options and no fragment, or IPv6 with no
  extension headers;
- its flags are ACK, and perhaps PSH, and it carries data;
- it has the same Ethernet header, addresses, ports, IP fields,
  TCP options and acknowledgment as the run, and the next sequence
  number;
- it is no longer than the run's first segment.

PSH or a short segment ends a run. The merged datagram has the first
frame's headers with the total length (and a new IPv4 header
checksum), the last frame's window, and PSH if any had it. The
segments' TCP checksums are not checked again. Frames stay in the
driver's buffers until the flush; e1000g flushes before it hands the
buffers back with RDT.

e1000g also throttles its interrupts to 20,000 a second (ITR, the
82574's EITR, igb's EITR), and has the profiling kernel's driver
counters.

A new STREAMS self-test feeds hand-built frames through the coalescer
with its deliveries caught (`lr_deliver`): a run of ten, a gap, a
changed acknowledgment, frames checked here (one wrong), a short
segment, a SYN, and sixty IPv6 segments (45, then 15), checking the
merged headers and that the data comes up whole and in order.

The tap rig of the offloads section, the receiving VM's speeds (MB/s),
no bad bytes in any checked stream:

| | 82576 (igb) | 82574 (e1000e) | 82540 (e1000) |
|---|---|---|---|
| IPv4, from Linux | 72 → 280–305 | 69 → 299–310 | 58–60 → 261–292 |
| IPv6, from Linux | 58–59 → 234–243 | 56–57 → 230–244 | 50–52 → 192–203 |
| IPv4, from Belka | 65–66 → 172–177 | 62 → 159–162 | 45–46 → 94–100 |
| IPv6, from Belka | 54–55 → 162–164 | 51–52 → 149–151 | 20 → 20 |

Belka to Belka is now held back by the sender. The 82540's IPv6 send
(no TSO) stays at 20 MB/s, as before. vionet, uecm and rge do not use
the coalescer yet.

## Shared writable mappings on ext2 (2026-12-26)

ext2 now sets `VFS_MAPWRITE`, so a `MAP_SHARED` mapping of an ext2 file
opened for writing may be writable, as on XFS and tmpfs. segvn already
marks a page dirty on the first write fault, and ext2's write-back
already wrote dirty pages; what it lacked was handling pages that the
write path had not prepared. Write-back (`ext2fs_flushpages`) now
readies each dirty page first (`page_prepare`):

- **Taken from its mappings.** `pvn_unmap()` removes every translation
  before the page is copied, so a store after the copy faults and
  dirties the page again, as on XFS
  ([Shared writable file mappings](#shared-writable-file-mappings-and-xfs-writeback-2026-12-07)).
  A page some mapping keeps (a locked one) is written and left dirty.
  A flush takes only the pages dirty when it began, so pages it dirties
  again cannot keep it going.
- **Holes get blocks.** A mapping can store into a hole, which the
  write path never sees. A hole block in a dirty page whose bytes are
  not all zero is allocated there (`ext2fs_bmap` with allocation, under
  `em_lock`), and the inode is written once at the end. A block that
  is still all zero stays a hole, so a sparse file stays sparse.
  Allocating needs `i_rwlock` held for update, so `VOP_PUTPAGE` now
  takes it that way, as XFS's does.
- **Nothing past the end of the file.** A mapping may store into the
  last page past the end of the file. Write-back zeroes that part of
  the page before writing it, so it never reaches the disk; and a
  write or truncation that grows the file zeroes the cached tail first
  (`ext2fs_zerotail`), so bytes left there never become the file's.

A full disk shows up at write-back: `msync` or `fsync` returns
`ENOSPC`, and the page stays dirty. Truncating a mapped file is still
refused (`ETXTBSY`), as before.

**Tests.** misctest's shared fault-around check now runs on ext2
rather than tmpfs, and a new check maps a sparse ext2 file and stores
into a written page, a hole and past the end: after `msync` the hole
has a block, the size is unchanged, the byte past the end is not
readable, and it reads as zero once the file grows over it. Stores
after an `msync`, into a plain and a locked page, reach the file at the
next one. By hand, a 16 MB sparse file written through a mapping (every
third page, plus a run) read back exactly after a remount, with only
the written pages allocated, on 4 KB and 1 KB block file systems; both
were clean under `e2fsck`.

dosfs still has no shared writable mappings.

## One tail write per cut segment (2026-12-27)

QEMU's 82540 sent IPv6 at about 20 MB/s, a fifth of its IPv4 rate. It
has no IPv6 segmentation offload (turning it on hangs the transmitter),
so IP cuts each large TCP segment into 1440-byte frames itself, and
e1000g wrote the transmit tail register once per frame. The network
profiler, which samples one call in 64, showed each tail write taking
about 38 µs: QEMU's model sends the frames on the spot, inside the
write, and 250,000 of them made up nearly all of the sender's time.

- **`MSGO_MORE`.** A new message offload bit says that another frame
  follows at once. IP's cutting loops (`ip.c`, `ip6.c`) set it on every
  piece of a cut segment but the last.
- **e1000g holds the tail write.** A frame marked `MSGO_MORE` is queued
  without telling the device, up to `E1K_TXHOLD` (64) frames and while
  a quarter of the ring is free; the next frame without the bit tells
  the device about all of them in one write. If the last piece never
  arrives (dropped on the way), a full ring, or the device's thread
  running for any reason, tells the device instead; a TCP stream would
  otherwise retransmit it. Other drivers ignore the bit.

Measured on the two-VM tap rig, MB/s; every checked stream arrived with
no bad bytes:

| 82540 | Before | After |
|---|---|---|
| IPv6, Belka to Belka | 20 | 57–59 |
| IPv6, Belka to Linux | 22–25 | 69–74 |

Tail writes for a 256 MB IPv6 send and receive fell from about 250,000
to 50,000. IPv4 on the 82540, and both families on the 82574 and 82576,
which segment in hardware, are unchanged.

## Receive coalescing for vionet and uecm (2026-12-27)

vionet and uecm now give their frames to dlether's receive coalescing,
as e1000g does ([Receive coalescing for e1000g](#receive-coalescing-for-e1000g-2026-12-26)).

- **vionet.** A frame in one buffer goes to the coalescer; a merged one
  (the host's own large segment, `MRG_RXBUF`) goes up as before, after
  whatever the coalescer holds. Buffers the coalescer holds are not
  reposted until it lets go: the refill batch may grow to `VN_RX_HOLD`
  (48) while it holds frames, and stays at 8 otherwise. It matters when
  the host does not merge segments itself, as with QEMU's user and
  socket back ends or a tap without offloads.
- **uecm.** The receive thread reads into a ring of 48 buffers. With a
  frame held, it asks whether the next read has already finished
  (`usb_bulk_done`, new, which does not wait or cancel) and lets go of
  what it holds before waiting for one that has not, so coalescing
  never adds delay.

Two changes to the coalescer came out of this:

- **Partial checksums merge.** A virtual device marks frames from its
  host's own stack as needing their checksum finished (`MSGO_CKPART`),
  and TCP already takes such frames as good. The coalescer did not
  merge them, so on virtio with the host's own merging off it merged
  nothing. Now they merge; a merged datagram goes up marked
  `MSGO_CKVALID | MSGO_TSO`, which IP forwarding cuts up and sums
  afresh, and a frame left alone keeps its own marking.
- **Only for streams that understand merged datagrams.** `fwdtest`
  plays hosts through a raw DLPI stream on a virtio device, and was
  handed 64 KB datagrams instead of the frames on the wire. dlether now
  notes which streams have asked what the driver offloads
  (`DL_OFFLOAD_REQ`, which IP sends) and merges only while every stream
  that could get IP or IPv6 frames has (`de_lro_ok`). A raw or
  promiscuous stream that has not asked sees frames as they came. This
  covers e1000g too.

Measured on the two-VM tap rig, MB/s, no bad bytes in any checked
stream:

| virtio, host merging off | Before | After |
|---|---|---|
| IPv4, Belka to Belka | 130–139 | 221–235 |
| IPv4, from Linux | 87–119 | 331–375 |
| IPv6, Belka to Belka | 102–121 | 185–201 |
| IPv6, from Linux | 99–142 | 294–310 |

With the profiling kernel, nine frames went up per merged datagram and
ACKs fell from 637,000 to 128,000 for 1.5 GB received. On QEMU's USB
network device, throughput is held to about 15–19 MB/s by the bus;
receive CPU fell from about 30% to 11%. virtio with the host's merging
on, and the 82574, are unchanged.

rge does not use the coalescer yet.

## A shared C++ runtime (2026-12-27)

**Decision:** GCC's runtime is shared as well as static. `libgcc_s.so.1`
(the unwinder and the helpers) and `libstdc++.so.6` are the base's, in
`/usr/lib64`, when the cross compiler has been built (`make
cross-compiler`); world's plist provides them to xbps (packages
`libgcc` and `libstdc++`, 14.2.0), so a C++ port runs without the
compiler. The compiler package adds `libgcc_s.so` and `libstdc++.so`,
the names the link-editor looks for, beside the archives.

- **What links what:** g++ links `libstdc++.so` and `libgcc_s.so`;
  `-static` links the archives, as before. gcc links C programs with the
  static `libgcc.a` and `libgcc_eh.a`, so they need no `libgcc_s`; with
  `-shared-libgcc` they take the shared one. A C++ program now needs
  `libstdc++.so.6`, `libgcc_s.so.1` and `libc.so.1`, and is small: a
  program that throws and prints is 10 KB, where the static one is
  25 MB.
- **Why:** with a static runtime each shared object had its own
  unwinder, with its own list of registered frames, and its own copy of
  libstdc++'s state. An exception could not leave the object that threw
  it, and a C++ library or loadable module could not hand its caller a
  `std::` object safely.
- **Frames are still registered** by the start files
  (`__register_frame_info`), now with the one `libgcc_s`. The unwinder
  does not look for `PT_GNU_EH_FRAME` through `dl_iterate_phdr`.
- **libgcc_s** is linked as Solaris's is: `-h`, `-z text`, `-z defs`,
  and libgcc's version script given to illumos ld as a mapfile, which
  takes System V's version syntax (`GCC_3.0` and on). libstdc++ has **no
  symbol versions** (`--enable-symvers=no`): Sun-style versions need GNU
  c++filt and Perl at build time, which a native rebuild on Belka would
  lack, and the two builds must agree.
- **libtool knows Belka** in GCC's tree (`libtool.m4`, and the generated
  `configure` of gcc and libstdc++): Belka links as Solaris does, with
  GCC as the compiler driver. Without that, libtool built no shared
  libraries, and gcc configured on Belka itself did not know it had a
  shared libgcc.
- **Size:** stripped as the images take them, `libstdc++.so.6` is
  3.4 MB and `libgcc_s.so.1` 190 KB. libstdc++ exports 4,580 symbols.

**Found on the way:**
- **GCC took illumos ld for a linker without hidden symbols or COMDAT
  groups**, since it trusts only GNU ld and a Solaris ld it can read the
  version of. So every C++ object put its inline functions, vtables and
  templates in `.gnu.linkonce` sections with default visibility, which
  made the shared libstdc++ need 270 text relocations (construction
  vtables reached PC-relatively), and was what the CMake string bug of
  phase 2 came from. GCC now takes both for Belka (patch 0007): C++
  objects use COMDAT groups, and hidden symbols are hidden.
- **libstdc++ asked for `-lm`, and so did g++** for every C++ program.
  mlibc keeps the maths in libc, and `libm.so` is the compiler's empty
  compatibility library, so programs needed the compiler installed to
  run. GCC's own libraries link with `-z ignore`, which drops it, and
  g++ no longer asks (`MATH_LIBRARY` is empty, as on Darwin).
- **mlibc's loader refused every program linked against
  `libgcc_s`.** illumos ld records the versions a program needs, and
  marks those inherited from the one it really needs `VER_FLG_INFO`,
  as Solaris's ld does; mlibc took any flag as an error. It now accepts
  informational and weak needs, and does not ask that the library
  define them. Nothing before had linked against a library with
  versions.
- **GCC's wrappers for the target's tools** found no `nm`, which
  libgcc's version map needs. The cross build gives configure a
  directory of the host's binutils (`--with-build-time-tools`).
- **The native assembler no longer built:** binutils reads core files
  through `<sys/procfs.h>` laid out as Linux's or Solaris's, and
  Belka's is now System V's flat `/proc` (the dbx work). The assembler
  is configured without it, and needs no core files.

**Ukiyo-e's C++ binding** (`lk.hpp`, `lkw.hpp`) and its gallery come
from the 0.1.0 tarball unchanged. The gallery is built by the cross g++
when there is one, against the shared runtime, and is in the images as
`/usr/bin/ukiyoe-gallery`; uktest runs its `--selftest` against the
server.

**Tested:** compilertest builds a C++ shared library and a loadable
module that throw to and through a program, and catches all three
exceptions there, natively on Belka.

**CMake** was built again (4.5.1_2) on Belka. It needs `libstdc++.so.6`,
`libgcc_s.so.1` and `libc.so.1`, all of them world's, and configured,
built and ran a C++ project with a shared library that throws into the
program.

**Images do not build the compiler.** They depend on the installed
`libstdc++.so.6`, which no rule makes, not on the runtime's stamp: that
has a rule, reached from mlibc, so a change to libc made every image
build (and even `make -n`, whose `+` recipes run) build GCC again.

**Not yet:** GCC's own test suites, and a native three-stage bootstrap
with these changes.

## Audio: levels kept, the chosen device taken up, USB levels (2026-12-27)

The three leftovers of [playback's milestone](#audioplay-audioctl-and-the-mix-heard-2026-12-17):

- **audiod keeps its state** in `/var/db/audiod/state`, a text file of
  the device chosen and each device's level and mute, by the devices'
  names (`hda`, `ac97`, `uaudio`), written whole and renamed at each
  change. A device takes its level again whenever it comes back,
  unplugged or after a restart, clamped to its range. audiod makes
  the directory as root and gives it to `_audio`; `-f` names another
  file, or none (aporttest's own server keeps none). This replaces the
  plan's `audioctl` at boot: the server is the one that knows when a
  device comes, which a boot script does not.
- **The device chosen is a name,** no longer a unit: units change as
  devices come and go. While another device plays, audiod looks each
  second for it, by the units' nodes: a node new since the last look
  is opened to learn its name; one known to be the chosen device but
  busy is tried again. When it opens, playback moves over to it at
  once. As decided with the user, nothing else is taken up: a device
  plugged in that was not chosen is left alone, as sndio does. Two
  devices of one name share a level and a choice; names are drivers'
  for now.
- **USB Audio has a hardware level:** the first feature unit with a
  volume control on the way from the stream's terminal to an output
  terminal (through mixers and selectors), its master channel's, else
  its first two channels' together, with mute if it has one. Its range
  and step come from the unit (GET_MIN, MAX, RES), in 1/256 dB, cut to
  whole steps about 0 dB so that 0 dB is a step; the level is set
  again at each start. uaudio's probe is given the whole configuration
  now, to find the control interface before the streaming one.

**Tests.** test-boot's QEMU has a USB audio device to plug in on cue
(`QEMU_MONITOR`), and `usr/tests/audiostate.sh`, from utiltest, checks:
- a level and mute written to the state, and shown again after
  `/etc/rc.d/audiod restart`;
- the USB device listed with a level on its hardware, given its own,
  and chosen;
- unplugged, the HDA playing; plugged in again while the player plays
  on, the USB device playing, with its level kept.

By a capture of QEMU's USB audio device, mute silences it and each
lower level is quieter, in order, but QEMU's model is not true to
decibels: -20 dB came out 1.5 dB down, -120 dB 24.5 dB down. It
spreads its own curve over the whole -128 to +8 dB range the device
reports. A real device's levels are untested.

## HDA: every output, jacks, 24-bit, any vendor (2026-12-27)

The HDA driver played one route, chosen at attach: the first line out,
else speaker, else headphones, on the first codec that had one. On a
desktop with a rear line out and a front headphone jack only one of
them played.

- **Every output plays:** each connected line out, speaker and
  headphone pin, on every codec (to eight), with a route to a
  converter. A route takes a converter another output on the codec has
  if it can reach one, else a free one, and is left out if it would set
  a selector another route uses to another input. A line out other than
  the first of its association (a surround pair's) is left out: the
  stream is stereo.
- **A stream for each codec,** all reading the one ring through one
  descriptor list, programmed alike and started together through
  SSYNC; the first's interrupts and position are the device's. QEMU
  fetches a stream once for each codec listening to it, which played
  two codecs at twice the rate on one stream, and a stream a codec is
  as valid on real controllers. Codecs past the controller's output
  streams are left out.
- **The level** is set on each output's amplifier nearest its
  converter, at the step nearest the level in decibels; the range shown
  is the first output's. Mute is the amplifier's, or for an output
  whose amplifier cannot mute, its pin turned off.
- **Jacks:** as decided with the user, speakers go quiet while
  headphones are in a jack that senses them; line outs play on. A
  thread reads the jacks' presence twice a second (asking the codec to
  sense first where a pin needs it), started only when there are both
  such a jack and a speaker; the speakers' pins are turned off and on.
  Unsolicited responses would need the CORB and RIRB, which the driver
  does not use.
- **24 and 32 bits:** if every output's converter has 32-bit samples,
  or 24, the device offers `AUDIO_S32LE` too (24-bit samples in the
  high bits of 32-bit containers), which audiod prefers.
- **Any vendor's controller** of the HDA class attaches, not only
  Intel's (AMD's, and others'). A controller with no analog output, a
  graphics card's HDMI audio, attaches to nothing.

**Tests.** test-audio's HDA has a second codec, QEMU's `hda-micro`
(a speaker), with its own capture; both are checked for the tone, and
the boot test's level checks run across both. Not covered by QEMU,
whose codecs are 16-bit and have no headphone jack: the 24 and 32-bit
formats, jack sensing and auto-mute, and real codecs' quirks. None of
it has run on real hardware.

## Audio recording (2026-12-28)

The playback stack of 2026-12-17 records too: in the kernel, HDA and
USB Audio drivers that fill a ring; in audiod, ports that record; and
`audiorecord(1)`.

- **Kernel: a capture device is a unit of its own,** as decided with
  the user: `AUDIO_CAPTURE` in `ai_flags`, the same one-open, mapped
  ring, position and poll (POLLIN) as playback, the position the
  frames put in the ring. A card that plays and records has two units,
  so audiod can hold one without the other. The boot tone's check
  (`audiotest`) times a capture device's position instead of playing.
- **HDA:** a second device, `hda-in`, on the first input stream, from
  one converter (ADC) on the first codec that has inputs: the stereo
  48 kHz one that reaches the most microphone and line-in pins. At
  each start it takes the input a jack senses plugged in, else the
  first not in a jack, else the first; microphones get the pin's bias
  (80%, else 50%). The level is the first amplifier with steps from
  the converter on. Its stream tag is one no output stream has. The
  two devices share the controller's interrupt mask and bus mastering
  (`hda_run`), which a stop used to clear outright.
- **USB Audio:** the xHCI driver's isochronous streams now go both
  ways, one of each per device (`ud_iso[2]`); an IN packet's callback
  is given the bytes it brought (short packets are normal). `uaudio`
  attaches a recording stream as `uaudio-in`: 16-bit, stereo or mono
  (a mono sample goes to both channels), asynchronous, adaptive or
  synchronous, its level the first feature unit back from the stream's
  terminal toward an input terminal.
- **audiod:** `AP_OPENREC` opens a recording port: the same ring, the
  other way (the server advances `r_read` as it writes, the client
  `r_write` as it reads), woken at the fill point, and an overrun
  counted (`r_dropped`, `AP_EV_DROPOUT`) when the ring is full.
  `AP_DRAIN` and `AP_FLUSH` are refused. The capture device is chosen
  apart from the playing one (`AP_SETDEVICE` on an input; `record
  NAME` in the state file), opened when a recording starts and closed
  two seconds after the last stops. At each of its periods its frames
  go, as floats with the device's level, to each recording port.
- **44.1 kHz recording:** a 48 to 44.1 kHz polyphase resampler (147
  phases of 52 taps), the playback resampler's filter at the same
  7.056 MHz rate split the other way, pushed a frame at a time.
- **Who may record:** as decided with the user, root and the group
  `audio` (gid 71, new, empty), by the connection's `SO_PEERCRED`:
  its uid 0, its gid the group's, or its user in the group's member
  list. Playback stays open to every local user.
- **libaport:** `ap_record_open`, `ap_readable`, `ap_read`, and
  `ap_record` (all the frames asked, starting the port).
  **audioctl** lists inputs and says which is recording; `-d` on one
  chooses it for recording. **audiorecord** writes a WAV file of
  16 or 32 bits, mono or stereo, at 44.1 or 48 kHz, for a time or
  until interrupted.

**Tests.** test-audio's HDA gained a third codec, QEMU's `hda-duplex`
on its `none` backend, the only one that records (the WAV backend does
not), and the boot check times `hda-in`. test-boot has the same codec,
and `rectest` records through audiod: a second at 48 kHz (S16), at
44.1 kHz (S32, mono) and as floats, each taking about a second, the
position moving at the rate, the samples silence; an overrun seen as
an event and a count; drain and flush refused; the input listed and
in use; and a user outside the group refused while one in its gid may.
`audiorecord -d 1` writes exactly a second. QEMU's recording is
silence, so no test checks that sound comes through, and its USB audio
device has no input, so USB recording, the xHCI IN streams, mono
microphones and the input feature-unit walk have not run. AC'97
recording was not asked for and is not done.

## AC'97 recording (2026-12-28)

The AC'97 driver records too, as `ac97-in`, a capture device of its
own like `hda-in`. Its PCM-in bus master is the PCM-out one at another
register block, so the driver now keeps two channels (`struct
ac97_chan`), each an audio device with its own ring and descriptor
list, sharing the interrupt (each channel's status checked in turn)
and bus mastering while either runs (`ac97_run`).

- **Input:** the microphone, through the codec's record selector, with
  its 20 dB boost on and its own path to the output muted, so it is
  not heard through the speakers. AC'97 cannot sense jacks, so line in
  is not offered; choosing between them would need a control audiod
  does not have.
- **Level:** the codec's record gain, 0 to +22.5 dB in 1.5 dB steps,
  with mute.
- **Not attached** if the codec never reports its converter ready.

**Tests.** test-audio's AC'97 plays to a file, and QEMU's file backend
cannot record, so the boot check now takes `audionorec=NAME` to pass
over one recording device, and test-audio's first boot passes over
`ac97-in`. A second boot, with only an AC'97 on QEMU's `none` backend,
checks that both its playback and its recording run at the rate. As
with HDA, QEMU records silence, so no test hears sound come through,
and none of it has run on a real codec.

## Ukiyo-e 0.1.2, and revoke(2) (2026-12-28)

`contrib/ukiyoe` is now Ukiyo-e 0.1.2 (import commit fbaab79e, as
released, less what Belka leaves out as before). 0.1.2 took Belka's
changes to 0.1.0 (ukdm, the Belka backend, the built-in keymap, the
`/tmp/ukiyoe-UID` socket) and adds a terminal, `ukiyoe-term`, an
xterm-compatible one on a pty, with its `termrc`, and manual pages for
every program. Belka's two later changes, the epoll wait in the Belka
backend and reaping the server's children on process descriptors, are
applied again on top. Three more, found building and testing it, are
meant for Ukiyo-e too (README.belka lists them):

- the terminal defines `_GNU_SOURCE` on `__belka__` as on `__linux__`,
  or Clang's build has no `posix_openpt`;
- ukdm's input takes `<sys/input.h>` on Belka even though Belka's GCC
  (the host's) also defines `__linux__`;
- ukdm's session child called `closelog()` after moving the display
  connection to descriptor 3, which syslog's socket had been, closing
  the display; it now closes the log first.

**Build** (`mk/ukiyoe.mk`): the terminal's library and program, with
its pty methods set as Belka has them (posix_openpt and grantpt, no
STREAMS modules to push, no openpty); ukdm from its Belka sources
(`ukdm_belka.c`, the `/etc/shadow` check, the shared greeter, input and
devices code), with `revoke(2)`. The images install `ukiyoe-term`,
`termrc` and the manual pages (sections 1, 3, 5 and 8; the gallery's
and hello's pages are links to the demo's), all in the ukiyoe fileset.

**revoke(2)**, as decided with the user: 0.1.2's ukdm ends what a
session left open on the input devices with `revoke(2)` rather than
Belka's `EVIOCREVOKEALL`, so Belka has the call now (287), as BSD's:
`revoke(path)` by the node's owner or the superuser cuts off every open
of the character device, the caller's included; reads and ioctls fail
(ENODEV for an input device), poll gives POLLHUP, and new opens are
as before. A node does it through a new vnode operation,
`vop_revoke`; only `/dev/input`'s nodes have one now (evdev's revoke
of every client, which `EVIOCREVOKEALL` shares), and others give
ENOTSUP, what is not a character device EINVAL. Terminals cannot be
revoked yet. libc has `revoke`; the compat library's stand-in, which
did nothing, is gone (NetBSD's init and nvi ignore its result, mksh
warns).

**Behaviour change in ukdm:** devices named with `-i` (a test's) are
no longer given to the user; only the system's `/dev/input` devices
are handed over and revoked. dmtest gives its keyboard FIFO to the
user itself, so it no longer checks the hand-over; inputtest checks
`revoke(2)` (another user's refused, root's ends every open, a new open
reads, ENOTSUP and EINVAL). uktest runs `ukiyoe-term` with a shell
that finds its terminal a `/dev/pts` slave, the window closing when it
ends. The terminal has not been used by hand on a desktop.

## libsndio over audiod, and mlibc's default standards (2026-12-31)

**libsndio** (`contrib/sndio`): sndio 1.10.0's library from OpenBSD
(ISC), so ported programs with a sndio back end play and record on
Belka, as the audio plan's "compatibility layer for ported programs"
had it. Its interface files (`sio.c`, `mio.c`, `sioctl.c`, `debug.c`,
the headers and manual pages) are imported as released; the Belka
changes are small and marked: every device name (`default`, `snd/N`,
`rsnd/N`) opens audiod, the aucat and sun back ends are gone, and MIDI
and control devices open nothing (levels are `audioctl`'s). The back
end is our own, `sio_aport.c` (MIT), over libaport, whose objects are
linked in with hidden symbols, so the library exports only sndio's
interface:

- parameters are fixed to what audiod takes: 16-bit, or 24 and 32 as
  32-bit words; one or two channels; 44100 or 48000 Hz; the buffer in
  whole blocks of 10 ms, at least two;
- a play port opens at `sio_start` and starts playing once its ring is
  full (or at `sio_stop`, which drains); a record port opens at
  `sio_start` too; `sio_setpar` after that reconnects;
- positions (`sio_onmove`) come from the ring's counts, played as
  written less what is still queued, recorded as read plus what is
  ready; `sio_pollfd` waits on the connections' descriptors, and adds
  POLLOUT when data can go now, so a non-blocking writer never blocks;
- `sio_setvol` is the port's level, 20·log10(v/127) dB, 0 muting;
- recording needs the `audio` group, as libaport's does.

The image has `libsndio.so.7`, `<sndio.h>`, `sndio.pc` and the manual
pages, and the base's world package provides `libsndio` and
`sndio-devel`, so a port's sndio dependency is met by the base as
curses is. sndiotest (in utiltest) plays a second in 4096-byte and
6-byte writes and checks its time and positions, plays polled and
non-blocking, records in short reads, is refused as another user, opens
both ways with two descriptors, and finds no MIDI or control devices.

**mlibc's default standards.** With no feature macros, mlibc defined
`_DEFAULT_SOURCE` but no POSIX level, so everything mlibc guards with
POSIX 2008 or later (`renameat`, for one) was hidden unless a program
asked for it, which glibc and musl do not make them do. And C++ under
`-std=c++NN` defines `__STRICT_ANSI__`, which hid POSIX altogether
(`realpath`): Linux's g++ defines `_GNU_SOURCE` for every C++ file;
Belka's does not. Now a program that names no standard, in C without
`-std=c99`-style strictness or in any C++, sees POSIX 2024 and X/Open
800 and the extensions; mlibc sets only its own internal levels, not
`_POSIX_C_SOURCE` or `_XOPEN_SOURCE`, so a program that defines them
after a header is not warned of a redefinition. Strict C (the base's
`-std=c99`) sees what it did. Both full suites pass with it.

## Ports phase 5, and two getaddrinfo fixes (2027-01-01)

Phase 5 of the ports, in the fork: openrsync (OpenBSD's, ISC, with an
`rsync` link, as it runs `rsync` for a local copy), wget, Ruby 3.4,
moc (Music On Console, over libsndio), and C++ ports now that the
runtime is shared: fmt, cppcheck (no GUI) and nghttp2's tools
(`nghttp`, `nghttpd`, `h2load`, with libev and c-ares). libcurl was
already curl's subpackage. Their libraries come too: libffi, libyaml,
popt, libmad, libid3tag, libogg, libvorbis, flac, libsamplerate and
gperf.

The fork's own changes, in README.belka: the cmake build style uses
the cmake port and make (Void's uses cmake-bootstrap and ninja);
templates that regenerate configure do it in post_patch, before the
hook that teaches libtool about Belka; distfiles are unpacked in
C.UTF-8, as bsdtar won't write a file name that isn't ASCII in the C
locale; the hook that rewrites Python interpreters no longer passes
`--` to the base's sed.

**`AI_ADDRCONFIG`** failed in every program (`EAI_SYSTEM`): mlibc
leaves the check of which families are configured to each system, and
Belka's had none. It is now musl's test, a UDP connect to each
family's loopback address, which sends nothing, so loopback counts;
nghttpd was the first to ask.

**getaddrinfo with no host** gave the IPv4 loopback address byte-
swapped (1.0.0.127): mlibc copied `INADDR_LOOPBACK` without `htonl`.
Ruby's configure tests that answer and, finding it wrong, built its
own getaddrinfo, which needs Solaris's `getipnodebyname`. It is in
network order now (a Belka change in `lookup.cpp`), and boottest
checks both the loopback and the passive answer.

**The socket header.** Belka's `<sys/socket.h>` is mlibc's Linux one,
so it lists families the kernel lacks (`AF_PACKET` and others), and a
program that tests the constant alone, as Ruby's socket extension
does, reaches for `<netpacket/packet.h>`. Ruby's template checks for
the header too; a header of Belka's own families would be the better
fix.

**iconv.** mlibc's iconv has the Unicode forms and the ISO-8859 sets,
but no Chinese, Japanese or Korean ones. autoconf's "working iconv"
test asks for EUC-JP; moc's template answers it, as moc converts only
to UTF-8.

**The compiler's GMP.** The base's GMP, MPFR and MPC are the native
compiler's own, static and built without `-fPIC`. Ruby's configure
found `gmp.h` and linked `libgmp.a` into `libruby.so`, and illumos ld,
where GNU ld refuses, left its data references as run-time `PC32`
relocations (`TEXTREL`, `DF_1_DISPRELPND`), which mlibc's loader
rejects: `ruby` died at its first start. Ruby is built
`--without-gmp`; a port that needs GMP in a shared library needs a
shared GMP port.

**moc** chooses sndio first only on OpenBSD; a patch does the same on
Belka. Its tags cache needs Berkeley DB and is left out, and a second
patch keeps its Berkeley DB error wrapper behind the same guard as the
rest of that code, which GCC 14 requires.
