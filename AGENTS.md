# Working on Belka

Belka is an MIT-licensed System V-style kernel. UnixWare guides the
interfaces, ABI numbering, and organisation. IRIX guides multiprocessing,
scheduling, VM, and VFS. The initial target is amd64 with Limine and UEFI.
Keep machine-independent code separate from the amd64 implementation so a
future port has clear interfaces. Stabilise amd64 SMP before adding ports.

## Before changing code

- Read `README.md` for the build and source map and the relevant sections
  of `doc/design/decisions.md` for subsystem contracts. The design record
  is chronological. Check later entries and the current implementation
  before relying on early descriptions. Record new design decisions with
  a date and link superseded decisions to their replacements.
- Read `HANDOFF.md` if present. It is local and git-excluded, and contains
  standing project rules, host setup, and previous test results. Check
  the working tree, `.gitmodules`, and the Makefile for current state.
- Read `CODING_STYLE.md`. Use **eight spaces** per indentation level in
  Belka C code, as specified by the README and design record. Follow an
  imported project's own style in its files, including mlibc's tabs.
- Keep changes scoped to the requested feature and preserve existing API
  and ABI contracts unless the task calls for a change.

## Clean room and licensing

- Prefer BSD- or MIT-licensed utilities when practical. ISC-licensed
  mandoc is the preferred manual-page toolset. Prefer NetBSD's pax
  implementation for the pax and tar utilities. Preserve the imported
  files' individual licences and notices.
- Reuse public SVR4, DDI/DKI, man-page, and ABI names and concepts. Write
  algorithms and internal layouts from behavioural descriptions. Copy
  constants or layouts only where an ABI requires them. Keep text from
  `irix-657m-docs/` and `uw2-docs/` out of code, comments, and commits.
  Keep those directories and `PARADIGM.md` out of Git.
- Keep Belka's ext2 implementation fresh and MIT-licensed. NetBSD's
  ext2fs is a reference for the file split, names, and policies.
- Give new Belka source files the existing header with
  `Copyright (c) 2026 Setsuna Software L.C.`, `Created: <date>`, and
  `SPDX-License-Identifier: MIT`. Keep imported code in its designated
  location with its original notices and licence. Add
  `Portions Copyright 2026 Setsuna Software L.C.` after the CDDL header
  for Belka changes to illumos sources. Keep each such change in its own
  commit when committing.

## Implementation

- Use C99 for Belka code. Support GCC and Clang. Put compiler extensions
  behind `<sys/compiler.h>` or machine-dependent headers with portable
  fallbacks. Use `<machine/atomic.h>` for atomics and barriers, and AT&T
  syntax in `.S` files. Keep the GNU make build free of Python.
- Kernel code lives in `sys/kern`, `sys/vm`, `sys/fs`, and `sys/dev`, with
  common headers in `sys/sys`. Machine-dependent code and headers live
  under `sys/arch/amd64`. Register new kernel sources in
  `sys/arch/amd64/conf/files.mk`.
- Read `doc/design/lock-order.md` for synchronization changes and update
  it alongside any lock addition or change. Spin locks raise to `splhi`.
  Keep blocking operations out of spin-locked paths, and check the lock
  order across callbacks, user-memory faults, and cross-CPU actions.
- For syscall or ABI changes, check `sys/kern/kern_syscall.c`, the kernel
  headers, and mlibc's `sysdeps/belka` and `abis/belka` together. Preserve
  existing numbers and the System V carry/error and return-register
  convention. Extend `tools/abicheck/abi.def` as needed to cover shared
  constants, sizes, and offsets. Keep raw `_lwp_create` LWP tests on
  `usr/tests/rawsys.h` because those LWPs lack mlibc TLS.
- System programs live under `usr/` and `contrib/`. Check `mk/userland.mk`
  and `tools/mkroot.sh` for build and image integration, `usr/lib/compat`
  for porting shims, and `etc/` for normal boot configuration.
- POSIX 2001 should be followed with any POSIX 2008 or later changes confirmed f  first. The *at calls were added for better compatibility, but posix spawn is
  not currently approved for instance. 

## Build and verify

- `make` builds the kernel. `make mlibc`, `make user-progs`,
  `make sys-progs`, and `make root-image` target the relevant userland
  build stages. Keep host overrides in local `config.mk`. See
  `doc/qemu-setup.md` for dependencies. mlibc needs GCC 14 or later or
  Clang, plus muon 0.7 or later and samurai.
- The illumos link-editor is the default. `LINKER=gnu` is the supported
  alternate for the kernel and programs, with shared libc objects still
  linked by illumos. Report illumos link failures and keep the selected
  linker for the task. Keep lld out of the build.
- Run `make test` for kernel and user-mode self-tests, including host
  checks of the two ext2 test images. Kernel self-tests live in
  `sys/kern/subr_selftest*.c` and user-mode tests in `usr/tests`.
  Use `make test-boot` for init, rc, login, and utilities, and
  `make test-console` for interactive serial and job control. `make run`
  boots the normal image to a serial login prompt.
- Run `make -j1 test-all` for the full suite. Serialize QEMU test targets
  within this checkout because they rebuild and write shared disk images.
  Check serial logs under the configuration's `build/` directory and
  verify whether QEMU used KVM or fell back to TCG. Use the matrix in
  `HANDOFF.md` for broader verification across compiler, linker,
  `INLINE_ASM=no`, `WERROR=yes`, and SMP configurations as relevant.
- Report the commands actually run and any verification gaps.

## Repository workflow

- Respect existing edits and treat the submodules as separate repositories.
  mlibc and ksenon-utils use `belka`, and illumos-ld uses `main`. When
  committing, keep one commit per coherent step and record intentional
  submodule pointer updates with the Belka change. Push only on explicit
  request. Publish any changed submodule commits before the parent commit
  that references them.
- Keep the user's email out of external services. Leave execution of
  downloaded external tools to the user, as specified in `HANDOFF.md`.
