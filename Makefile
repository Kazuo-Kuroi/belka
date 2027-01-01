#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-07
# SPDX-License-Identifier: MIT
#
# Top-level build for the Belka kernel.
#
# Variables:
#   TOOLCHAIN   gcc (default) or clang
#   INLINE_ASM  yes (default) or no; "no" builds the out-of-line
#               fallback paths that a compiler without GNU inline
#               assembly would use
#   WERROR      yes to treat warnings as errors
#   NET_PROFILE yes to build optional network instrumentation
#   LINKER      illumos (default) or gnu: the link-editor for the
#               kernel and user programs (mk/linker-*.mk)
#   SMP         number of CPUs given to QEMU (default 4)
#   GCC_VERSION with TOOLCHAIN=gcc, build with gcc-N and g++-N (say 14)
#
# Settings for one host (GCC_VERSION, say) may go in config.mk, which is
# read first if it exists and is not kept in git.
#
# Targets: all, iso, run, test, test-fault, test-apfault, test-stack,
# test-uaf, test-reboot, test-all, limine, clean, distclean.
#

-include config.mk

ARCH            ?= amd64
TOOLCHAIN       ?= gcc
LINKER          ?= illumos
INLINE_ASM      ?= yes
WERROR          ?= no
NET_PROFILE     ?= no
SMP             ?= 4
MEM             ?= 512M

# Outputs that depend on the link-editor are kept apart for each.
ifeq ($(LINKER),illumos)
LDSUFFIX        :=
else
LDSUFFIX        := -$(LINKER)ld
endif

BUILD           := build/$(ARCH)-$(TOOLCHAIN)
ifneq ($(INLINE_ASM),yes)
BUILD           := $(BUILD)-noasm
endif
BUILD           := $(BUILD)$(LDSUFFIX)
ifeq ($(NET_PROFILE),yes)
BUILD           := $(BUILD)-netprof
endif

.DEFAULT_GOAL   := all

include mk/toolchain-$(TOOLCHAIN).mk
include sys/arch/$(ARCH)/conf/files.mk
include mk/illumos-ld.mk
include mk/linker-$(LINKER).mk

LIMINE_VERSION  := 11.2.1
LIMINE_DIR      := build/limine-$(LIMINE_VERSION)
OVMF_CODE       ?= /usr/share/OVMF/OVMF_CODE_4M.fd

# A test disk with a known pattern in every sector, attached as a
# modern-only virtio block device. Tests write only to its last 384
# sectors, so the pattern elsewhere survives from run to run.
HOSTCC          ?= cc
DISK            := build/test-disk.img
DISK_NVME       := build/test-disk-nvme.img
DISK_SWAP       := build/test-disk-swap.img
DISK_SATA       := build/test-disk-sata.img
DISK_USB        := build/test-disk-usb.img
DISK_UAS        := build/test-disk-uas.img
DISK_GPT        := build/test-disk-gpt.img
MKGPT           := build/tools/mkgpt
MKDISK          := build/tools/mkdisk

# Two ext2 images, rebuilt before every QEMU run because the tests write
# to them: vd1 with 1 KB blocks and vd2 with 4 KB blocks.
EXT2_1K         := build/test-ext2-1k.img
EXT2_4K         := build/test-ext2-4k.img
EXT2_4KN        := build/test-ext2-4kn.img
E2FSCK          ?= /sbin/e2fsck
MKE2FS          ?= /sbin/mke2fs
DEBUGFS         ?= /sbin/debugfs

# FAT images, empty, rebuilt with the ext2 ones (tools/mkfat.sh): vd4 to
# vd6, and vd7, a copy of Limine's EFI image, which is only read.
FAT12           := build/test-fat12.img
FAT16           := build/test-fat16.img
FAT32           := build/test-fat32.img
FAT_LIMINE      := build/test-fat-limine.img
FSCK_FAT        ?= /sbin/fsck.fat
MKFS_FAT        ?= /sbin/mkfs.fat

KERNEL          := $(BUILD)/belka
ISO             := $(BUILD)/belka.iso
TEST_ISO        := $(BUILD)/belka-test.iso
FAULT_ISO       := $(BUILD)/belka-fault.iso
APFAULT_ISO     := $(BUILD)/belka-apfault.iso
STACK_ISO       := $(BUILD)/belka-stack.iso
UAF_ISO         := $(BUILD)/belka-uaf.iso
REBOOT_ISO      := $(BUILD)/belka-reboot.iso
BOOT_ISO        := $(BUILD)/belka-boot.iso
AUDIO_ISO       := $(BUILD)/belka-audio.iso
AUDIO_REC_ISO   := $(BUILD)/belka-audio-rec.iso

INCLUDES        := -nostdinc -isystem $(CC_INCLUDE) \
                   -Isys -Isys/arch/$(ARCH)/include -Isys/external

WARNINGS        := -Wall -Wextra -Wstrict-prototypes -Wmissing-prototypes \
                   -Wpointer-arith -Wshadow -Wcast-qual
ifeq ($(WERROR),yes)
WARNINGS        += -Werror
endif

DEFINES         := -D_KERNEL
ifeq ($(NET_PROFILE),yes)
DEFINES         += -DBELKA_NET_PROFILE
endif
ifneq ($(INLINE_ASM),yes)
DEFINES         += -DBELKA_NO_INLINE_ASM
endif

CFLAGS          := -std=c99 -pedantic $(WARNINGS) -O2 -g \
                   -ffreestanding -fno-builtin -fno-common \
                   -fno-strict-aliasing -fno-stack-protector \
                   -fno-pic -fno-pie -fno-omit-frame-pointer \
                   -fno-asynchronous-unwind-tables -fno-unwind-tables \
                   $(MD_CFLAGS) $(TC_CFLAGS) $(DEFINES) $(INCLUDES)
# uACPI and Belka's glue to it: C11 as uACPI is written, with its
# options (sizes given to frees, printf-style logging) and include path,
# and without the warnings Belka's own code is held to.
UACPI_DEFINES   := -DUACPI_SIZED_FREES -DUACPI_FORMATTED_LOGGING
UACPI_CFLAGS    := $(filter-out -std=c99 -pedantic -Wmissing-prototypes \
                   -Wstrict-prototypes -Wshadow -Wcast-qual,$(CFLAGS)) \
                   -std=gnu11 -Isys/external/uacpi/include $(UACPI_DEFINES)
$(BUILD)/sys/external/uacpi/%.o: CFLAGS := $(UACPI_CFLAGS) \
                   -Wno-unused-parameter -Wno-sign-compare
$(BUILD)/sys/dev/acpi/acpi_uacpi.o $(BUILD)/sys/dev/acpi/acpi_namespace.o: \
                   CFLAGS := $(UACPI_CFLAGS)
ASFLAGS         := -g -fno-pic -fno-pie $(MD_ASFLAGS) $(TC_CFLAGS) $(DEFINES) $(INCLUDES)

SRCS            := $(MI_SRCS) $(MD_SRCS)
OBJS            := $(patsubst %,$(BUILD)/%.o,$(basename $(SRCS)))

# Linked first and last: they mark the kernel's segments (kernel_begin.S).
KERNEL_BEGIN    := $(BUILD)/$(basename $(KERNEL_BEGIN_SRC)).o
KERNEL_END      := $(BUILD)/$(basename $(KERNEL_END_SRC)).o
KERNEL_OBJS     := $(KERNEL_BEGIN) $(OBJS) $(KERNEL_END)

.PHONY: FORCE mlibc mlibc-shared ext2-images user-progs all iso run test test-fault test-apfault test-stack test-uaf \
	test-reboot test-boot test-console test-sysinstall test-gpupanic test-audio test-all limine clean distclean

all: $(KERNEL)

$(KERNEL): $(KERNEL_OBJS) $(LDSCRIPT) $(KERNEL_MAP) $(LD_DEPS) \
                tools/check-kernel.sh
	$(LINK_KERNEL) $(KERNEL_OBJS)
	sh tools/check-kernel.sh $@

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -MMD -MP -c -o $@ $<

-include $(KERNEL_OBJS:.o=.d)

limine: $(LIMINE_DIR)/.stamp

$(LIMINE_DIR)/.stamp: tools/fetch-limine.sh
	sh tools/fetch-limine.sh $(LIMINE_VERSION) $(LIMINE_DIR)
	@touch $@

iso: $(ISO)

# mkiso.sh kernel limine-dir timeout cmdline output
ISO_DEPS        := $(KERNEL) $(LIMINE_DIR)/.stamp tools/mkiso.sh $(DISK) \
                   $(DISK_NVME) $(DISK_SATA) $(DISK_GPT) $(DISK_USB) $(DISK_UAS) \
                   $(DISK_SWAP)

$(ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 3 "" $@

$(TEST_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "selftest debugexit" $@

$(FAULT_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "selftest debugexit testfault" $@

$(APFAULT_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "selftest debugexit testapfault" $@

$(STACK_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "selftest debugexit teststack" $@

$(UAF_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "selftest debugexit testuaf" $@

$(REBOOT_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "selftest debugexit testreboot" $@

$(AUDIO_ISO): $(KERNEL) $(LIMINE_DIR)/.stamp tools/mkiso.sh
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 \
	    "audiotest audionorec=ac97-in debugexit" $@

$(AUDIO_REC_ISO): $(KERNEL) $(LIMINE_DIR)/.stamp tools/mkiso.sh
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "audiotest debugexit" $@

$(BOOT_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "debugexit pciuser=3:00.0" $@


$(MKDISK): tools/mkdisk.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -o $@ tools/mkdisk.c

# The test disk, and copies of it for each kind of disk the self-tests
# drives (NVMe, SATA on q35's AHCI, and USB mass storage), as each gets
# written.
$(DISK) $(DISK_NVME) $(DISK_SATA) $(DISK_USB) $(DISK_UAS): $(MKDISK)
	$(MKDISK) $@

# The self-tests' swap (vd8): 16 MB of nothing, written over each time.
$(DISK_SWAP):
	@mkdir -p $(dir $@)
	truncate -s 16M $@

# The boot test's swap (vd3): 512 MB, for swaptest to fill.
SWAP_TEST_IMG   := build/test-boot-swap.img
$(SWAP_TEST_IMG):
	@mkdir -p $(dir $@)
	truncate -s 512M $@

$(MKGPT): tools/mkgpt.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -o $@ tools/mkgpt.c

# The test disk again, partitioned (GPT): entries 1, 2 and 4, in the
# pattern's sectors, for the partition self-tests. (A copy with its
# primary header gone would not do for the backup: OVMF mends it from
# the backup before the kernel boots, so the self-test breaks it.)
GPT_PARTS       := 2048,4095,efi,ESP 4096,12287,linux,belka-root \
                   -n 4 12288,16000,swap
$(DISK_GPT): $(MKDISK) $(MKGPT)
	$(MKDISK) $@
	$(MKGPT) $@ $(GPT_PARTS)

# The guest's processor: everything the host offers, with an invariant
# TSC, which Belka's nanosecond clock needs (QEMU leaves it out of
# "max"); QEMU_CPU=qemu64 tests the clock-tick fallback.
QEMU            ?= qemu-system-x86_64
QEMU_CPU        ?= max,+invtsc
QEMU_HDA        ?= ich9-intel-hda
QEMU_USB_AUDIO  ?= -device usb-audio,bus=audioxhci.0,audiodev=usbaudio
# An Intel IOMMU (VT-d DMA and interrupt remapping), first, before the
# devices it remaps; QEMU_IOMMU= (empty) runs without one. Interrupt
# remapping under KVM needs the I/O APIC in QEMU (a split irqchip).
QEMU_IOMMU      ?= -machine kernel-irqchip=split \
                   -device intel-iommu,intremap=on
QEMU_BASE       := -machine q35,accel=kvm:tcg -cpu $(QEMU_CPU) -smp $(SMP) -m $(MEM) \
                   -drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
                   -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
                   $(QEMU_IOMMU)
# The self-test boots: the raw test disk and the two ext2 images, the
# test disk again on an NVMe controller and on q35's AHCI (with the
# CD-ROM the ISO is on), a virtio-net device on QEMU's user-mode network (no host privilege), at a
# station address usr/tests/nettest.c expects, and two more on a hub of
# their own, for usr/tests/fwdtest.c (the IP interface, and the hosts).
# The Intel and Realtek devices share that hub for usr/tests/ethertest.c.
TEST_MAC        := 52:54:00:12:34:56
TEST_MAC1       := 52:54:00:12:34:57
TEST_MAC2       := 52:54:00:12:34:58
TEST_MAC3       := 52:54:00:12:34:59
TEST_MAC4       := 52:54:00:12:34:5a
TEST_MAC5       := 52:54:00:12:34:5b
TEST_MAC6       := 52:54:00:12:34:5c
TEST_MAC7       := 52:54:00:12:34:5d
QEMU_FLAGS      := $(QEMU_BASE) \
                   -drive file=$(DISK),if=none,id=vd0,format=raw \
                   -device virtio-blk-pci,drive=vd0,disable-legacy=on \
                   -drive file=$(EXT2_1K),if=none,id=vd1,format=raw \
                   -device virtio-blk-pci,drive=vd1,disable-legacy=on \
                   -drive file=$(EXT2_4K),if=none,id=vd2,format=raw \
                   -device virtio-blk-pci,drive=vd2,disable-legacy=on \
                   -drive file=$(DISK_GPT),if=none,id=vd3,format=raw \
                   -device virtio-blk-pci,drive=vd3,disable-legacy=on \
                   -drive file=$(FAT12),if=none,id=vd4,format=raw \
                   -device virtio-blk-pci,drive=vd4,disable-legacy=on \
                   -drive file=$(FAT16),if=none,id=vd5,format=raw \
                   -device virtio-blk-pci,drive=vd5,disable-legacy=on \
                   -drive file=$(FAT32),if=none,id=vd6,format=raw \
                   -device virtio-blk-pci,drive=vd6,disable-legacy=on \
                   -drive file=$(FAT_LIMINE),if=none,id=vd7,format=raw,readonly=on \
                   -device virtio-blk-pci,drive=vd7,disable-legacy=on \
                   -drive file=$(DISK_SWAP),if=none,id=vd8,format=raw \
                   -device virtio-blk-pci,drive=vd8,disable-legacy=on \
                   -drive file=$(DISK_NVME),if=none,id=nv0,format=raw \
                   -device nvme,drive=nv0,serial=belka0 \
                   -drive file=$(EXT2_4KN),if=none,id=nv1,format=raw \
                   -device nvme,drive=nv1,serial=belka4k,logical_block_size=4096,physical_block_size=4096 \
                   -drive file=$(DISK_SATA),if=none,id=sd0,format=raw \
                   -device ide-hd,drive=sd0,bus=ide.0 \
                   -device qemu-xhci,id=xhci,p2=8,p3=8 \
                   -device usb-kbd,bus=xhci.0,port=1 \
                   -device usb-hub,bus=xhci.0,port=2 \
                   -device usb-kbd,bus=xhci.0,port=2.1 \
                   -device usb-hub,bus=xhci.0,port=2.2 \
                   -device usb-kbd,bus=xhci.0,port=2.2.3 \
                   -device usb-mouse,bus=xhci.0,port=4,id=usbmouse \
                   -device usb-tablet,bus=xhci.0,port=2.3 \
                   -audiodev none,id=usbaudio0 \
                   -device usb-audio,bus=xhci.0,port=2.4,id=usbaudio,audiodev=usbaudio0 \
                   -drive file=$(DISK_USB),if=none,id=ud0,format=raw \
                   -device usb-storage,bus=xhci.0,port=3,drive=ud0 \
                   -drive file=$(DISK_UAS),if=none,id=ud1,format=raw \
                   -device usb-uas,bus=xhci.0,port=5,id=uas \
                   -device scsi-hd,bus=uas.0,scsi-id=0,lun=0,drive=ud1 \
                   -chardev pipe,id=ucom0,path=$(BUILD)/test-ucom \
                   -device usb-serial,bus=xhci.0,port=7,chardev=ucom0 \
                   -nic none -netdev user,id=n0 \
                   -device virtio-net-pci,netdev=n0,mac=$(TEST_MAC),disable-legacy=on \
                   -netdev hubport,id=h1,hubid=1 \
                   -device virtio-net-pci,netdev=h1,mac=$(TEST_MAC1),disable-legacy=on \
                   -netdev hubport,id=h2,hubid=1 \
                   -device virtio-net-pci,netdev=h2,mac=$(TEST_MAC2),disable-legacy=on \
                   -netdev hubport,id=h3,hubid=1 \
                   -device e1000e,netdev=h3,mac=$(TEST_MAC3) \
                   -netdev hubport,id=h4,hubid=1 \
                   -device e1000,netdev=h4,mac=$(TEST_MAC4) \
                   -netdev hubport,id=h5,hubid=1 \
                   -device rtl8139,netdev=h5,mac=$(TEST_MAC5) \
                   -device virtio-keyboard-pci,disable-legacy=on \
                   -device virtio-tablet-pci,disable-legacy=on \
                   -device virtio-serial-pci -chardev null,id=vcon0 \
                   -device virtconsole,chardev=vcon0 \
                   -netdev hubport,id=h6,hubid=1 \
                   -device pcie-root-port,id=rpigb,chassis=9,slot=9 \
                   -device igb,bus=rpigb,netdev=h6,mac=$(TEST_MAC6) \
                   -netdev hubport,id=h7,hubid=1 \
                   -device usb-net,bus=xhci.0,port=6,netdev=h7,mac=$(TEST_MAC7) \
                   -device edu \
                   -display none -no-reboot
# A normal boot: the root image (tools/mkroot.sh) as vd0, and the
# virtio-net device on QEMU's user-mode network, which /etc/rc.conf
# configures, with $(2) after the user-mode network's id for options of
# its own. For "run": SSH_PORT, if set, is a port on the host's loopback that
# QEMU forwards to Belka's ssh (port 22), as "ssh -p 2222 user@localhost"
# reaches it with SSH_PORT=2222.
SSH_PORT        ?=
QEMU_DISPLAY    ?= none
comma           := ,
RUN_NETOPTS     := $(if $(SSH_PORT),$(comma)hostfwd=tcp:127.0.0.1:$(SSH_PORT)-:22)
QEMU_ROOT_FLAGS = $(QEMU_BASE) \
                   -drive file=$(1),if=none,id=vd0,format=raw \
                   -device virtio-blk-pci,drive=vd0,disable-legacy=on \
                   -nic none -netdev user,id=n0$(2) \
                   -device virtio-net-pci,netdev=n0,disable-legacy=on \
                   -display $(if $(3),$(3),none) -no-reboot

# The C library: mlibc, from the contrib/mlibc submodule (the belka
# branch of github.com/Kazuo-Kuroi/mlibc), built with muon and samurai
# (C implementations of meson and ninja), with the same compiler as the
# kernel, and installed into a sysroot. The first configure fetches
# mlibc's own subprojects (frigg and the freestanding headers) with git.
#
# It is built twice: as libc.a, for static programs, and as the runtime
# linker ld.so.1 and libc.so.1, which the illumos link-editor links
# whatever LINKER says (through tools/ld/illumos-cc, since mlibc links
# through the compiler driver with GNU ld's options). Both go in
# /usr/lib64, with SVR4's versioned names; dynamic programs name
# /usr/lib64/ld.so.1 as their interpreter. A build is configured afresh
# when its options or its cross file change.
MUON            ?= muon
SAMU            ?= samu
MLIBC_SRC       := contrib/mlibc
MLIBC_OPTS      := -Dprefix=/usr -Dlibdir=lib64 -Dbuildtype=debugoptimized \
                   -Duse_freestnd_hdrs=enabled -Dlibgcc_dependency=false \
                   -Dsysdeps=belka -Ddefault_library_paths=/usr/lib64
MLIBC_BUILD     := build/mlibc-muon-$(TOOLCHAIN)
MLIBC_A         := $(MLIBC_BUILD)/libc.a
MLIBC_CROSS     := $(MLIBC_BUILD).cross
MLIBC_SO_BUILD  := build/mlibc-shared-$(TOOLCHAIN)
MLIBC_SO_CROSS  := $(MLIBC_SO_BUILD).cross
MLIBC_SO        := $(MLIBC_SO_BUILD)/libc.so.1
MLIBC_LDSO      := $(MLIBC_SO_BUILD)/ld.so.1
SYSROOT         := build/sysroot-$(TOOLCHAIN)
SYSLIB          := $(SYSROOT)/usr/lib64
MLIBC           := $(SYSLIB)/libc.a
MLIBC_SHARED    := $(SYSLIB)/libc.so.1
DYN_INTERP      := /usr/lib64/ld.so.1

# Configure the mlibc build in $(1) with the options $(2), unless it was
# configured so already and its cross file ($(3)) is no newer.
define MLIBC_SETUP
	@test -f $(MLIBC_SRC)/meson.build || { echo "$(MLIBC_SRC):" \
	    "run git submodule update --init" >&2; exit 1; }
	@if [ ! -f $(1)/build.ninja ] || \
	    [ "$$(cat $(1).opts 2>/dev/null)" != "$(strip $(2))" ] || \
	    [ $(3) -nt $(1)/build.ninja ]; then \
		rm -rf $(1) && \
		$(MUON) -C $(MLIBC_SRC) setup $(2) $(abspath $(1)) && \
		echo "$(strip $(2))" > $(1).opts; \
	fi
endef

# samu decides what to rebuild; libc.a's time changes only when it does.
$(MLIBC_A): $(MLIBC_CROSS) FORCE
	$(call MLIBC_SETUP,$(MLIBC_BUILD),-pcross:$(abspath $(MLIBC_CROSS)) \
	    $(MLIBC_OPTS) -Ddefault_library=static,$(MLIBC_CROSS))
	$(SAMU) -C $(MLIBC_BUILD)

# The cross files, with the toolchain's compilers (CC and CXX) and the
# paths filled in. Each is replaced only when that changes it, which
# configures its build afresh.
MLIBC_SUBST     = @sed -e 's|@CC@|$(CC)|' -e 's|@CXX@|$(CXX)|' \
	    -e 's|@ILLUMOS_CC@|$(abspath tools/ld/illumos-cc)|' \
	    -e 's|@LD@|$(abspath $(ILLUMOS_LD))|' \
	    -e 's|@RTLIB@|$(LIBC_RTLIB)|' $< > $@.new && \
	    { cmp -s $@.new $@ && rm -f $@.new || mv $@.new $@; }

$(MLIBC_CROSS): tools/mlibc/$(TOOLCHAIN).cross FORCE
	@mkdir -p build
	$(MLIBC_SUBST)

$(MLIBC_SO_CROSS): tools/mlibc/$(TOOLCHAIN)-shared.cross FORCE
	@mkdir -p build
	$(MLIBC_SUBST)

$(MLIBC_SO): $(MLIBC_SO_CROSS) $(ILLUMOS_LD) FORCE
	$(call MLIBC_SETUP,$(MLIBC_SO_BUILD),-pcross:$(abspath \
	    $(MLIBC_SO_CROSS)) $(MLIBC_OPTS) -Ddefault_library=shared \
	    -Dsoversion=1,$(MLIBC_SO_CROSS))
	$(SAMU) -C $(MLIBC_SO_BUILD)

# samu links ld.so.1 before libc.so.1. (An empty recipe, or make would
# try its built-in rules.)
$(MLIBC_LDSO): $(MLIBC_SO) ;

# muon installs every file again, so the sysroot is made afresh only
# when libc.a was rebuilt; otherwise every program would be relinked.
# The shared objects are installed over it.
# The headers it installs, and the build files that list them: a change
# to those alone leaves libc.a as it was, and must still be installed.
MLIBC_HDRS      := $(shell find contrib/mlibc/sysdeps/belka contrib/mlibc/abis/belka \
                   contrib/mlibc/options -name '*.h' -o -name meson.build \
                   2>/dev/null) contrib/mlibc/meson.build

# Headers the kernel shares with user programs, installed as they are:
# /proc's (System V's, in place of glibc's Linux <sys/procfs.h>).
KERNEL_UHDRS    := sys/sys/procfs.h sys/sys/fault.h

$(MLIBC): $(MLIBC_A) $(MLIBC_HDRS) $(KERNEL_UHDRS)
	rm -rf $(SYSROOT)
	$(MUON) -C $(MLIBC_BUILD) install -d $(abspath $(SYSROOT))
	cp $(KERNEL_UHDRS) $(SYSROOT)/usr/include/sys/
	@touch $@

$(MLIBC_SHARED): $(MLIBC_SO) $(MLIBC)
	$(MUON) -C $(MLIBC_SO_BUILD) install -d $(abspath $(SYSROOT))
	@touch $@

mlibc: $(MLIBC) $(MLIBC_SHARED)
mlibc-shared: $(MLIBC_SHARED)

# The kernel's ABI as mlibc's headers describe it must match the
# kernel's own headers (tools/abicheck).
ABICHECK        := build/abicheck-$(TOOLCHAIN)

$(ABICHECK)/ok: tools/abicheck/kernel.c tools/abicheck/libc.c \
                tools/abicheck/abi.def $(MLIBC) $(wildcard sys/sys/*.h)
	@mkdir -p $(ABICHECK)
	$(HOSTCC) -std=c99 -ffreestanding -Isys -Isys/arch/$(ARCH)/include \
	    -o $(ABICHECK)/kernel tools/abicheck/kernel.c
	$(ABICHECK)/kernel > $(ABICHECK)/kernel-abi.h
	$(LIBC_CC) $(LIBC_CFLAGS) -I$(ABICHECK) -c -o $(ABICHECK)/libc.o \
	    tools/abicheck/libc.c
	@touch $@

# The user-mode test programs, built against mlibc and put in /bin on
# both ext2 images; usr/tests/rawsys.h gives them the kernel's own
# interfaces where they test those. They are linked dynamically, and
# libctest also statically (libctest-static); dyntest-pie is dyntest
# as a position-independent program. dyntest also uses
# libdt.so.1, a library of the tests' own, found through its run path
# $ORIGIN/../lib. They are linked with the link-editor itself rather
# than through the compiler driver, so that both toolchains link the
# same way.
# Time zones: Belka's zic (usr/sbin/zic), built for the host, compiles
# the tz database's sources (contrib/tzdata) into build/zoneinfo, the
# root's /usr/share/zoneinfo. The process self-tests get a few zones,
# their names flattened (America/New_York as America_New_York), in /p/tz.
HOST_ZIC        := build/tools/zic
TZDATA_SRCS     := $(addprefix contrib/tzdata/,africa antarctica asia \
                   australasia europe northamerica southamerica etcetera \
                   factory backward)
TZDATA_TABS     := $(addprefix contrib/tzdata/,zone.tab zone1970.tab \
                   zonenow.tab iso3166.tab version)
ZONEINFO        := build/zoneinfo
TZ_TEST_DIR     := build/tz-test
TZ_TEST_ZONES   := America/New_York America/Sao_Paulo Europe/Dublin \
                   Europe/London Australia/Lord_Howe Pacific/Apia \
                   Asia/Kolkata Africa/Casablanca Antarctica/Troll \
                   America/St_Johns Pacific/Chatham Etc/UTC

$(HOST_ZIC): usr/sbin/zic/zic.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -std=c99 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra \
	    -o $@ usr/sbin/zic/zic.c

# zic replaces each file it writes, and cp each test zone.
$(ZONEINFO).stamp: $(HOST_ZIC) $(TZDATA_SRCS) $(TZDATA_TABS)
	$(HOST_ZIC) -d $(ZONEINFO) $(TZDATA_SRCS)
	cp $(TZDATA_TABS) $(ZONEINFO)/
	mkdir -p $(TZ_TEST_DIR)
	for z in $(TZ_TEST_ZONES); do \
	        cp $(ZONEINFO)/$$z $(TZ_TEST_DIR)/$$(echo $$z | tr / _) || exit 1; \
	done
	touch $@

zoneinfo: $(ZONEINFO).stamp

LIBC_DIR        := build/user-libc-$(TOOLCHAIN)$(LDSUFFIX)
LIBC_DBGDIR     := $(LIBC_DIR)-debug
LIBC_PROGS      := hello segv argtest utest sigtest lwptest libctest \
                   threadtest dyntest credtest ttytest ptytest sproctest \
                   strtest nettest iptest udptest tcptest fwdtest \
                   ethertest ip6test maptest epolltest pidfdtest mqtest coretest \
                   tztest ntptest ucomtest
LIBC_SPROGS     := libctest-static sproctest-static
LIBC_PIEPROGS   := dyntest-pie
# Commands the tests run, from usr/bin and usr/sbin: coretest reads its
# core with pstack, ntptest sets the clock with ntpdate.
LIBC_TOOLS      := pstack ntpdate
LIBC_DBGBINS    := $(addprefix $(LIBC_DBGDIR)/,$(LIBC_PROGS))
LIBC_DBINS      := $(addprefix $(LIBC_DIR)/,$(LIBC_PROGS) $(LIBC_PIEPROGS) \
                   $(LIBC_TOOLS))
LIBC_SBINS      := $(addprefix $(LIBC_DIR)/,$(LIBC_SPROGS))
# With the zones the tests read (/p/tz).
LIBC_BINS       := $(LIBC_DBINS) $(LIBC_SBINS) $(ZONEINFO).stamp
LIBC_CFLAGS     := -std=c99 -O2 -g -Wall -Wextra -Werror -nostdinc \
                   -isystem $(SYSROOT)/usr/include -isystem $(CC_INCLUDE) \
                   -fno-stack-protector
LIBC_CRT0       := $(SYSLIB)/crt1.o $(SYSLIB)/crti.o
LIBC_CRTN       := $(SYSLIB)/crtn.o
# The test images' shared objects: mlibc's in /usr/lib64 (which the
# process self-test links to the image's), the tests' own in /lib.
LIBC_SODIR      := build/lib64-$(TOOLCHAIN)
LIBC_SOS        := $(LIBC_SODIR)/ld.so.1 $(LIBC_SODIR)/libc.so.1
TESTLIB_DIR     := build/testlib-$(TOOLCHAIN)$(LDSUFFIX)
TESTLIB         := $(TESTLIB_DIR)/libdt.so.1

# Belka's own crtbegin and crtend, for the illumos link-editor.
CRT_DIR         := build/crt-$(TOOLCHAIN)

$(CRT_DIR)/%.o: usr/lib/crt/%.S
	@mkdir -p $(CRT_DIR)
	$(LIBC_CC) -c -o $@ $<

LIBC_PROG_DEPS  := $(MLIBC) $(MLIBC_SHARED) $(ABICHECK)/ok \
                   usr/tests/rawsys.h \
                   $(PROGRAM_BEGIN) $(PROGRAM_END) $(LD_DEPS)

$(LIBC_DBGDIR)/%-static: usr/tests/%.c $(LIBC_PROG_DEPS)
	@mkdir -p $(LIBC_DBGDIR)
	$(LIBC_CC) $(LIBC_CFLAGS) -fno-pic -fno-pie -c -o $@.o $<
	$(LINK_PROGRAM) $(LIBC_CRT0) $(PROGRAM_BEGIN) $@.o $(MLIBC) \
	    $(LIBC_RTLIB) $(PROGRAM_END) $(LIBC_CRTN)

$(TESTLIB): usr/tests/libdt.c $(LIBC_PROG_DEPS)
	@mkdir -p $(TESTLIB_DIR) $(LIBC_DBGDIR)
	$(LIBC_CC) $(LIBC_CFLAGS) -fPIC -c -o $(LIBC_DBGDIR)/libdt.o $<
	$(call LINK_SHARED,libdt.so.1) $(LIBC_DBGDIR)/libdt.o \
	    $(SYSLIB)/libc.so

TEXTREL_OBJ := $(LIBC_DBGDIR)/textrel_amd64.o
$(TEXTREL_OBJ): usr/tests/textrel_amd64.S
	@mkdir -p $(LIBC_DBGDIR)
	$(LIBC_CC) -c -o $@ $<

$(LIBC_DBGDIR)/dyntest: usr/tests/dyntest.c $(TEXTREL_OBJ)
$(LIBC_DBGDIR)/ip6test: usr/tests/ip6test.c sys/netinet/ip6_var.h sys/sys/spf.h
$(LIBC_DBGDIR)/fwdtest: usr/tests/fwdtest.c sys/sys/spf.h

# tztest's expected lines.
$(LIBC_DBGDIR)/tztest: usr/tests/tztest-expect.h

$(LIBC_DBGBINS) $(LIBC_DBGDIR)/isotest: $(LIBC_DBGDIR)/%: usr/tests/%.c $(LIBC_PROG_DEPS) \
                $(TESTLIB)
	@mkdir -p $(LIBC_DBGDIR)
	$(LIBC_CC) $(LIBC_CFLAGS) -fno-pic -fno-pie \
	    $(if $(filter dyntest,$*),-DBELKA_TEXTREL_TEST) -c -o $@.o $<
	$(call LINK_DYNAMIC,$(DYN_INTERP),$(if $(filter dyntest,$*),\
	    '$$ORIGIN/../lib')) $(LIBC_CRT0) $(PROGRAM_BEGIN) $@.o \
	    $(if $(filter dyntest,$*),$(TEXTREL_OBJ) $(TESTLIB)) $(SYSLIB)/libc.so \
	    $(LIBC_RTLIB) $(PROGRAM_END) $(LIBC_CRTN)

$(LIBC_DBGDIR)/pstack: usr/bin/pstack/pstack.c sys/sys/core.h \
                sys/sys/procfs.h $(LIBC_PROG_DEPS)
	@mkdir -p $(LIBC_DBGDIR)
	$(LIBC_CC) $(LIBC_CFLAGS) -fno-pic -fno-pie -c -o $@.o $<
	$(call LINK_DYNAMIC,$(DYN_INTERP),) $(LIBC_CRT0) $(PROGRAM_BEGIN) \
	    $@.o $(SYSLIB)/libc.so $(LIBC_RTLIB) $(PROGRAM_END) $(LIBC_CRTN)

$(LIBC_DBGDIR)/ntpdate: usr/sbin/ntpdate/ntpdate.c $(LIBC_PROG_DEPS)
	@mkdir -p $(LIBC_DBGDIR)
	$(LIBC_CC) $(LIBC_CFLAGS) -fno-pic -fno-pie -c -o $@.o $<
	$(call LINK_DYNAMIC,$(DYN_INTERP),) $(LIBC_CRT0) $(PROGRAM_BEGIN) \
	    $@.o $(SYSLIB)/libc.so $(LIBC_RTLIB) $(PROGRAM_END) $(LIBC_CRTN)

$(LIBC_DBGDIR)/%-pie: usr/tests/%.c $(LIBC_PROG_DEPS) $(TESTLIB) $(PIE_BEGIN) \
                $(PIE_END)
	@mkdir -p $(LIBC_DBGDIR)
	$(LIBC_CC) $(LIBC_CFLAGS) $(LIBC_PIE_CFLAGS) -c -o $@.o $<
	$(call LINK_PIE,$(DYN_INTERP),'$$ORIGIN/../lib') $(LIBC_CRT0) $(PIE_BEGIN) \
	    $@.o $(TESTLIB) $(SYSLIB)/libc.so $(LIBC_RTLIB) $(PIE_END) \
	    $(LIBC_CRTN)

$(LIBC_SBINS): $(LIBC_DIR)/%: $(LIBC_DBGDIR)/%
	@mkdir -p $(LIBC_DIR)
	$(LINK_PROGRAM) -s $(LIBC_CRT0) $(PROGRAM_BEGIN) $<.o $(MLIBC) \
	    $(LIBC_RTLIB) $(PROGRAM_END) $(LIBC_CRTN)

# GNU strip rewrites the illumos link-editor's dynamic objects wrongly
# (moving segments), and removes initialized TLS from static LOAD ranges.
# Static tests are linked again with -s; dynamic programs are copied, and
# the shared objects are linked again with the link-editor's -s:
# samu's command for each is run with it. The images get the shared
# objects with the programs.
$(LIBC_DBINS): $(LIBC_DIR)/%: $(LIBC_DBGDIR)/% $(LIBC_SOS)
	@mkdir -p $(LIBC_DIR)
	cp $< $@

$(LIBC_SODIR)/%.so.1: $(MLIBC_SO_BUILD)/%.so.1
	@mkdir -p $(LIBC_SODIR)
	cd $(MLIBC_SO_BUILD) && \
	    eval "$$($(SAMU) -t commands $*.so.1 | tail -1)" \
	    -Wl,-s -o $(abspath $@)

user-progs: $(LIBC_BINS)

include mk/userland.mk
include mk/ukiyoe.mk
include mk/native-compiler.mk
include mk/native-build.mk

EXT2_DIRS       = $(LIBC_DIR) usr/lib64=$(LIBC_SODIR) \
                  lib=$(TESTLIB_DIR) tz=$(TZ_TEST_DIR)

# Every recipe that boots the kernel rebuilds the images first, since a
# prerequisite would run only once for all the boots of one make run.
MKEXT2          = @mkdir -p build && \
                  sh tools/mkext2.sh $(EXT2_1K) 1024 $(EXT2_DIRS) && \
                  sh tools/mkext2.sh $(EXT2_4K) 4096 $(EXT2_DIRS) && \
                  cp $(EXT2_4K) $(EXT2_4KN) && \
                  MKFS_FAT=$(MKFS_FAT) sh tools/mkfat.sh build \
                  $(LIMINE_DIR)/limine-uefi-cd.bin

ext2-images: $(LIBC_BINS)
	$(MKEXT2)

# A normal boot to a login prompt on the serial console, with the root
# image; "root" has no password. "run-selftest" boots the self-tests.
run: $(ISO) $(ROOT_IMG)
ifeq ($(ROOT_FS),ext2fs)
	@# A boot that did not end in halt leaves the image dirty, which the
	@# kernel mounts read-only; repair it here, as Belka has no fsck yet.
	$(E2FSCK) -p $(ROOT_IMG) || [ $$? -le 1 ]
endif
	$(QEMU) $(call QEMU_ROOT_FLAGS,$(ROOT_IMG),$(RUN_NETOPTS),$(QEMU_DISPLAY)) \
	    -cdrom $(ISO) \
	    -serial mon:stdio

run-selftest: $(TEST_ISO) $(DISK) $(LIBC_BINS)
	$(MKEXT2)
	$(QEMU) $(QEMU_FLAGS) -cdrom $(TEST_ISO) -serial mon:stdio

# The kernel reports its result through the QEMU debug-exit device:
# QEMU exits with 33 after a clean halt and 35 after a panic. "test"
# expects a clean run; "test-fault" makes the kernel touch an unmapped
# address and expects the resulting panic; "test-apfault" does the same
# on a secondary processor; "test-stack" and "test-uaf" check that stack
# overflow and use after free are caught, and "test-reboot" a reset.
# Each runs the self-tests first, so each may take 180 seconds
# (QEMU_TIMEOUT): on one processor they take about a minute and a half,
# half a minute of it fwdtest waiting out a reassembly.
test: $(TEST_ISO) $(LIBC_BINS)
	$(MKEXT2)
	@# The USB serial port's pipe character device: two FIFOs.
	test -p $(BUILD)/test-ucom.in || mkfifo $(BUILD)/test-ucom.in
	test -p $(BUILD)/test-ucom.out || mkfifo $(BUILD)/test-ucom.out
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),180)" \
	    QEMU_MONITOR="$$(printf '%s\n%s\n%s' \
	    'selftest: usb: unplug the mouse|device_del usbmouse' \
	    'selftest: usb: unplug the audio device|device_del usbaudio' \
	    'ucomtest: send|@$(BUILD)/test-ucom.in belka-ucom-in')" \
	    QEMU_MONITOR_LOG=$(BUILD)/test-monitor.log \
	    QEMU_CAPTURE=$(BUILD)/test-ucom.out \
	    sh tools/qemu-test.sh pass $(BUILD)/test-serial.log \
	    $(QEMU) $(QEMU_FLAGS) -cdrom $(TEST_ISO)
	@# What ucomtest wrote to its USB serial port reached the host.
	grep -q belka-ucom-out $(BUILD)/test-monitor.log
	@# The kernel unmounted both file systems; they must be clean and
	@# hold what the self-tests left for us.
	$(E2FSCK) -fn $(EXT2_1K)
	$(E2FSCK) -fn $(EXT2_4K)
	$(E2FSCK) -fn $(EXT2_4KN)
	sh tools/check-ext2.sh $(DEBUGFS) $(EXT2_1K) $(EXT2_4K)
	sh tools/check-fat.sh $(FSCK_FAT) $(FAT12) $(FAT16) $(FAT32)

test-fault: $(FAULT_ISO) $(LIBC_BINS)
	$(MKEXT2)
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),180)" \
	QEMU_EXPECT="panic: page fault" sh tools/qemu-test.sh panic \
	    $(BUILD)/test-fault-serial.log \
	    $(QEMU) $(QEMU_FLAGS) -cdrom $(FAULT_ISO)

test-apfault: $(APFAULT_ISO) $(LIBC_BINS)
	$(MKEXT2)
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),180)" \
	QEMU_EXPECT="panic: page fault" sh tools/qemu-test.sh panic \
	    $(BUILD)/test-apfault-serial.log \
	    $(QEMU) $(QEMU_FLAGS) -cdrom $(APFAULT_ISO)

# A kernel stack overflow must hit the guard page and double fault.
test-stack: $(STACK_ISO) $(LIBC_BINS)
	$(MKEXT2)
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),180)" \
	QEMU_EXPECT="double fault" sh tools/qemu-test.sh panic \
	    $(BUILD)/test-stack-serial.log \
	    $(QEMU) $(QEMU_FLAGS) -cdrom $(STACK_ISO)

# A write to freed kmem must be caught when the object is reused.
test-uaf: $(UAF_ISO) $(LIBC_BINS)
	$(MKEXT2)
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),180)" \
	QEMU_EXPECT="modified after free" sh tools/qemu-test.sh panic \
	    $(BUILD)/test-uaf-serial.log \
	    $(QEMU) $(QEMU_FLAGS) -cdrom $(UAF_ISO)

# A reboot through the ACPI reset register makes QEMU, run with
# -no-reboot, exit with status 0.
test-reboot: $(REBOOT_ISO) $(LIBC_BINS)
	$(MKEXT2)
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),180)" \
	QEMU_EXPECT="rebooting" sh tools/qemu-test.sh reset \
	    $(BUILD)/test-reboot-serial.log \
	    $(QEMU) $(QEMU_FLAGS) -cdrom $(REBOOT_ISO)

# The USB audio device test-boot plugs in for usr/tests/audiostate.sh.
BOOT_UAUDIO     := device_add usb-audio,bus=xhci.0,port=4,audiodev=usbnone

# check-mix: the mixing scene in test-boot's capture (below).
MIXCHECK        := $(BUILD)/check-mix

$(MIXCHECK): tools/check-mix.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -std=c99 -O2 -Wall -Wextra -o $@ $< -lm

# The system as booted: init, /etc/rc, getty, login and the shell, with
# A USB keyboard, mouse and tablet, for usr/tests/inputtest.c's /dev/input;
# an HDA controller and codec playing to nothing, for usr/tests/pcmtest.c
# and, through audiod, usr/tests/audiodtest.c and aporttest.c, and a
# second codec recording QEMU's silence for usr/tests/rectest.c; its output
# is kept (test-boot.wav), and tools/check-mix.c finds and measures the
# scene usr/tests/mixscene.sh played into it; and a USB audio device
# that QEMU's monitor plugs in, unplugs and plugs in again when
# usr/tests/audiostate.sh says so on the console.
# usr/tests/boottest run from /etc/rc.local on the test root image. It
# halts through uadmin, which must leave the image clean; the console
# must have shown init's getty.
# Beside them: QEMU's edu device and a virtio-rng function, each behind
# a root port of its own, for usr/tests/pcitest.c, and a virtio-net
# function behind a third (bus 3), on a user-mode network of its own and
# behind the IOMMU, which the boot leaves to a user driver (pciuser=)
# for usr/tests/uvnettest.c; and a second kernel-driven virtio-net
# function (vionet1), on a network of its own, which nothing plumbs, for
# usr/tests/detachtest.c to take from its driver and give back; and,
# beside the standard VGA the console is on, an ATI RV100 behind a
# fourth root port, for rv100d -t (usr/sbin/rv100d).
test-boot: $(BOOT_ISO) $(ROOT_DEPS) $(SYS_DIR)/boottest $(SYS_DIR)/exectest \
                $(SYS_DIR)/swaptest $(SYS_DIR)/waittest $(SYS_DIR)/proctest $(SYS_DIR)/ipctest $(SYS_DIR)/timertest $(SYS_DIR)/priotest $(SYS_DIR)/mlocktest $(SYS_DIR)/misctest \
                $(SYS_DIR)/tmpfsrace $(SYS_DIR)/pcitest $(SYS_DIR)/inputtest $(SYS_DIR)/shmtest \
                $(SYS_DIR)/pcmtest $(SYS_DIR)/mixtest $(SYS_DIR)/audiodtest \
                $(SYS_DIR)/aporttest $(SYS_DIR)/rectest $(SYS_DIR)/sndiotest $(SYS_DIR)/wavgen \
                usr/tests/mixscene.sh \
                usr/tests/audiostate.sh \
                $(MIXCHECK) \
                $(SYS_DIR)/disptest $(SYS_DIR)/dmtest $(SYS_DIR)/uktest \
                $(SYS_DIR)/uvnettest $(SYS_DIR)/dlpromisc \
                $(SYS_DIR)/detachtest $(SYS_DIR)/fbtest $(SYS_DIR)/gfxtest \
                $(SYS_DIR)/parfix usr/tests/partest.sh \
                $(SWAP_TEST_IMG) \
                usr/tests/utiltest.sh \
                usr/tests/fattest.sh \
                usr/tests/compiler.sh usr/tests/buildtools.sh \
                $(SYS_DIR)/pksigtest usr/tests/signify.sh usr/tests/xbps.sh \
                usr/tests/sysinstall.sh \
                $(wildcard contrib/openbsd/regress/usr.bin/signify/*) \
                contrib/ksenon-utils/tests/run.sh
	$(MKROOT_TEST)
	$(MKDATA_TEST)
	$(MKFAT_TEST)
	rm -f $(BUILD)/test-boot.wav
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),$(if $(wildcard build/native-compiler-sdk/compiler.stamp),600,60))" \
	QEMU_EXPECT="boottest: 0 failures$$(printf '\nlogin: ')" \
	QEMU_MONITOR="$$(printf '%s\n%s\n%s' \
	    'audiostate: plug the USB audio device|$(BOOT_UAUDIO),id=ua1' \
	    'audiostate: unplug the USB audio device|device_del ua1' \
	    'audiostate: plug it again|$(BOOT_UAUDIO),id=ua2')" \
	QEMU_MONITOR_LOG=$(BUILD)/test-boot-monitor.log \
	    sh tools/qemu-test.sh pass $(BUILD)/test-boot-serial.log \
	    $(QEMU) $(call QEMU_ROOT_FLAGS,$(ROOT_TEST_IMG)) -cdrom $(BOOT_ISO) \
	    -drive file=$(DATA_TEST_IMG),if=none,id=vd1,format=raw \
	    -device virtio-blk-pci,drive=vd1,disable-legacy=on \
	    -drive file=$(FAT_TEST_IMG),if=none,id=vd2,format=raw \
	    -device virtio-blk-pci,drive=vd2,disable-legacy=on \
	    -drive file=$(SWAP_TEST_IMG),if=none,id=vd3,format=raw \
	    -device virtio-blk-pci,drive=vd3,disable-legacy=on \
	    -device pcie-root-port,id=rp1,chassis=1,slot=1 \
	    -device edu,bus=rp1 \
	    -device pcie-root-port,id=rp2,chassis=2,slot=2 \
	    -device virtio-rng-pci,bus=rp2,disable-legacy=on \
	    -device pcie-root-port,id=rp3,chassis=3,slot=3 \
	    -netdev user,id=un1,net=10.0.3.0/24 \
	    -device virtio-net-pci,bus=rp3,netdev=un1,mac=52:54:00:12:34:60,disable-legacy=on,iommu_platform=on \
	    -netdev user,id=un2,net=10.0.4.0/24 \
	    -device virtio-net-pci,netdev=un2,mac=52:54:00:12:34:61,disable-legacy=on \
	    -vga std -device pcie-root-port,id=rp4,chassis=4,slot=4 \
	    -device ati-vga,model=rv100,bus=rp4 \
	    -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0,port=1 \
	    -device usb-mouse,bus=xhci.0,port=2 \
	    -device usb-tablet,bus=xhci.0,port=3 \
	    -audiodev wav,id=pcmaudio,path=$(BUILD)/test-boot.wav,out.frequency=48000 \
	    -device ich9-intel-hda,id=hda \
	    -device hda-output,bus=hda.0,audiodev=pcmaudio \
	    -audiodev none,id=hdain -device hda-duplex,bus=hda.0,audiodev=hdain \
	    -audiodev none,id=usbnone
	$(MIXCHECK) $(BUILD)/test-boot.wav
	$(FSCK_FAT) -n $(FAT_TEST_IMG)
	$(E2FSCK) -fn $(ROOT_TEST_IMG)
	$(E2FSCK) -fn $(DATA_TEST_IMG)

# A session at the console, typed through a socket by tools/condrive
# (usr/tests/console.script), on a fresh copy of the normal root image:
# root's login on the console, line editing, ^C, job control, logging
# out and in, and halt, which must leave the image clean.
CONDRIVE        := build/tools/condrive
ROOT_CON_IMG    := build/root-console-$(TOOLCHAIN)$(LDSUFFIX).img

$(CONDRIVE): tools/condrive.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -o $@ tools/condrive.c

test-console: $(BOOT_ISO) $(ROOT_DEPS) $(CONDRIVE) usr/tests/console.script \
                tools/console-test.sh
	sh tools/mkroot.sh $(ROOT_CON_IMG) $(SYS_DIR) $(LIBC_SODIR)
	sh tools/console-test.sh $(CONDRIVE) usr/tests/console.script \
	    $(BUILD)/test-console-serial.log \
	    $(QEMU) $(call QEMU_ROOT_FLAGS,$(ROOT_CON_IMG)) -cdrom $(BOOT_ISO)
	$(E2FSCK) -fn $(ROOT_CON_IMG)

# An upgrade with sysinstall, there and back, on a disk that boots itself
# (tools/sysinstall-test.sh). QEMU restarts when the system does.
SYSINST_TEST_DIR := $(BUILD)/sysinstall-test

test-sysinstall: $(ROOT_LIVE_IMG) $(KERNEL) $(LIMINE_DIR)/.stamp $(MKESP) \
          $(MKGPT) $(CONDRIVE) usr/tests/sysinstall.script \
          usr/tests/sysinstall-new.script \
          usr/tests/sysinstall-boot.sh usr/tests/sysinstall-next.sh \
          tools/sysinstall-test.sh tools/console-test.sh
	@mkdir -p $(SYSINST_TEST_DIR)
	sh tools/sysinstall-test.sh $(SYSINST_TEST_DIR) $(ROOT_LIVE_IMG) \
	    $(SYS_DIR) $(LIBC_SODIR) $(KERNEL) $(LIMINE_DIR) $(MKESP) $(MKGPT) \
	    $(CONDRIVE) $(XFS_MKFS_NATIVE) $(BUILD)/test-sysinstall-serial.log \
	    $(QEMU) $(QEMU_BASE) -nic none -display none

ISO9660_TEST_DIR := $(BUILD)/iso9660-test

$(ISO9660_TEST_DIR)/boot.iso: $(KERNEL) $(LIMINE_DIR)/.stamp tools/mkiso.sh
	@mkdir -p $(dir $@)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 "debugexit single init=/bin/sh" $@

.PHONY: test-iso9660
test-iso9660: $(ISO9660_TEST_DIR)/boot.iso $(ROOT_DEPS) $(CONDRIVE) \
          $(LIBC_DBGDIR)/isotest usr/tests/iso9660.script \
          tools/mkiso9660-test.sh tools/console-test.sh
	sh tools/mkiso9660-test.sh $(ISO9660_TEST_DIR) $(LIBC_DBGDIR)/isotest
	sh tools/mkroot.sh $(ISO9660_TEST_DIR)/root.img $(SYS_DIR) $(LIBC_SODIR)
	sh tools/console-test.sh $(CONDRIVE) usr/tests/iso9660.script \
	    $(ISO9660_TEST_DIR)/serial.log $(QEMU) \
	    $(call QEMU_ROOT_FLAGS,$(ISO9660_TEST_DIR)/root.img,$(comma)restrict=on) \
	    -cdrom $(ISO9660_TEST_DIR)/boot.iso \
	    -drive file=$(ISO9660_TEST_DIR)/plain.iso,if=none,id=iso1,format=raw,readonly=on \
	    -device virtio-blk-pci,drive=iso1,disable-legacy=on \
	    -drive file=$(ISO9660_TEST_DIR)/rock.iso,if=none,id=iso2,format=raw,readonly=on \
	    -device virtio-blk-pci,drive=iso2,disable-legacy=on \
	    -drive file=$(ISO9660_TEST_DIR)/bad.iso,if=none,id=iso3,format=raw,readonly=on \
	    -device virtio-blk-pci,drive=iso3,disable-legacy=on \
	    -drive file=$(ISO9660_TEST_DIR)/rock-4k.iso,if=none,id=iso4,format=raw,readonly=on \
	    -device nvme,serial=belka-iso9660,id=isonvme \
	    -device nvme-ns,bus=isonvme,drive=iso4,logical_block_size=4096,physical_block_size=4096

# Host-only journal format regressions and an offline image inspector.
XFS_LOGCHECK    := build/tools/xfs-logcheck
XFS_LOG_FIXTURE := build/tools/xfs-log-fixture
XFS_MKFS_NATIVE := build/tools/mkfs-blkx
XFS_FORMAT_HDR  := sys/fs/xfs/xfs_format.h

$(XFS_LOGCHECK): tools/xfs-logcheck.c tools/xfs-log-replay.c tools/xfs-log-free.c \
                 tools/xfs-native-check.c tools/xfs-native-dir.c tools/xfs-native-check.h \
                 tools/xfs-log-replay.h sys/fs/xfs/xfs_logfmt.c $(XFS_FORMAT_HDR)
	@mkdir -p $(dir $@)
	$(HOSTCC) -std=c99 -O2 -Wall -Wextra -Werror -iquote sys \
	    -o $@ $(filter %.c,$^)

$(XFS_MKFS_NATIVE): tools/mkfs-blkx.c sys/fs/xfs/xfs_logfmt.c $(XFS_FORMAT_HDR)
	@mkdir -p $(dir $@)
	$(HOSTCC) -std=c99 -O2 -Wall -Wextra -Werror -iquote sys \
	    -o $@ $(filter %.c,$^)

# Prerequisites are read where they are: this one is defined above.
test-sysinstall: $(XFS_MKFS_NATIVE)

.PHONY: xfs-native-tools
xfs-native-tools: $(XFS_MKFS_NATIVE) $(XFS_LOGCHECK)

XFS_ROOT_ISO    := $(BUILD)/belka-root-seed.iso
XFS_ROOT_TIMEOUT ?= 1200

$(XFS_ROOT_ISO): $(ISO_DEPS)
	sh tools/mkiso.sh $(KERNEL) $(LIMINE_DIR) 0 \
	    "debugexit rootro single init=/bin/sh" $@

ifeq ($(ROOT_FS),xfs)
$(ROOT_LIVE_IMG): ROOT_DEVICE = ud0p2
$(ROOT_IMG) $(ROOT_LIVE_IMG): $(ROOT_DEPS) $(XFS_MKFS_NATIVE) \
                    $(XFS_LOGCHECK) $(CONDRIVE) tools/mkxfs-root.sh \
                    tools/xfs-root-install.sh tools/xfs-root-install.script | $(XFS_ROOT_ISO)
	XFS_ROOT_TIMEOUT=$(XFS_ROOT_TIMEOUT) sh tools/mkxfs-root.sh \
	    $@ $(or $(ROOT_DEVICE),vd0) $(SYS_DIR) $(LIBC_SODIR) \
	    $(XFS_MKFS_NATIVE) $(XFS_LOGCHECK) $(CONDRIVE) $(QEMU) \
	    $(QEMU_BASE) -nic none -display none -no-reboot -cdrom $(XFS_ROOT_ISO)

.PHONY: test-xfs-root
test-xfs-root: $(ROOT_IMG) $(BOOT_ISO) $(CONDRIVE) $(XFS_LOGCHECK) \
                    usr/tests/xfs-root-dirty.script usr/tests/xfs-root-recover.script
	cp --sparse=always $(ROOT_IMG) $(BUILD)/test-xfs-root.img
	QEMU_TIMEOUT=$(or $(QEMU_TIMEOUT),240) \
	    sh tools/console-test.sh $(CONDRIVE) usr/tests/xfs-root-dirty.script \
	    $(BUILD)/test-xfs-root-dirty.log $(QEMU) \
	    $(call QEMU_ROOT_FLAGS,$(BUILD)/test-xfs-root.img) -cdrom $(BOOT_ISO)
	QEMU_TIMEOUT=$(or $(QEMU_TIMEOUT),240) \
	    sh tools/console-test.sh $(CONDRIVE) usr/tests/xfs-root-recover.script \
	    $(BUILD)/test-xfs-root-recover.log $(QEMU) \
	    $(call QEMU_ROOT_FLAGS,$(BUILD)/test-xfs-root.img) -cdrom $(BOOT_ISO)
	$(XFS_LOGCHECK) --native $(BUILD)/test-xfs-root.img
endif

$(XFS_LOG_FIXTURE): tools/xfs-log-fixture.c sys/fs/xfs/xfs_logfmt.c $(XFS_FORMAT_HDR)
	@mkdir -p $(dir $@)
	$(HOSTCC) -std=c99 -O2 -Wall -Wextra -Werror -iquote sys \
	    -o $@ $(filter %.c,$^)

.PHONY: test-xfs-log
test-xfs-log: $(XFS_LOGCHECK) $(XFS_LOG_FIXTURE) tools/test-xfs-log.sh
	sh tools/test-xfs-log.sh $(XFS_LOGCHECK) $(XFS_LOG_FIXTURE)

.PHONY: test-xfs-native
test-xfs-native: xfs-native-tools $(XFS_LOG_FIXTURE) tools/test-xfs-native.sh
	sh tools/test-xfs-native.sh $(XFS_MKFS_NATIVE) $(XFS_LOGCHECK) $(XFS_LOG_FIXTURE)

# XFS fixtures need a host mkfs.xfs with V4 support. xfs_db, xfs_repair and
# xfs_logprint default to the same directory; set XFS_DB, XFS_REPAIR and
# XFS_LOGPRINT to override. A dirty fixture is recovered on vd3 and checked
# with xfs_repair -n, then tools/xfs-crash-test.sh cuts power at every write
# of recovery on copies of both sector sizes.
# The writer changes attributes, sizes and names on copies of both V4
# images (vd4 and the second NVMe namespace), which tools/xfs-writer-check.sh
# then checks with xfs_repair -n, xfs_logprint and xfs_db.
# maptest goes on the V4 images, so that running it there also execs from XFS.
MKFS_XFS        ?= mkfs.xfs
XFS_TEST_DIR    := $(BUILD)/xfs-test
XFS_TOOLS_DIR    = $(dir $(shell command -v $(MKFS_XFS)))
XFS_DB_CMD       = $(or $(XFS_DB),$(XFS_TOOLS_DIR)xfs_db)
XFS_REPAIR_CMD   = $(or $(XFS_REPAIR),$(XFS_TOOLS_DIR)xfs_repair)
XFS_LOGPRINT_CMD = $(or $(XFS_LOGPRINT),$(XFS_TOOLS_DIR)xfs_logprint)

.PHONY: test-xfs
test-xfs: test-xfs-log $(BOOT_ISO) $(ROOT_DEPS) $(CONDRIVE) \
          $(LIBC_DIR)/maptest $(XFS_LOGCHECK) \
          usr/tests/xfs-console.script usr/tests/xfs-cut.script \
          usr/tests/xfs-cut-check.script tools/xfs-crash-test.sh \
          tools/xfs-writer-check.sh \
          tools/mkxfs-test.sh tools/console-test.sh
	MKFS_XFS=$(MKFS_XFS) $(if $(XFS_DB),XFS_DB=$(XFS_DB)) \
	    $(if $(XFS_REPAIR),XFS_REPAIR=$(XFS_REPAIR)) \
	    sh tools/mkxfs-test.sh $(XFS_TEST_DIR) $(LIBC_DIR)/maptest $(XFS_LOGCHECK)
	sh tools/mkroot.sh $(XFS_TEST_DIR)/root.img $(SYS_DIR) $(LIBC_SODIR)
	cd $(XFS_TEST_DIR) && sha256sum v4.img v5.img v4-4k.img > preboot.sha
	cp --sparse=always $(XFS_TEST_DIR)/dirty.img $(XFS_TEST_DIR)/recover.img
	sh tools/console-test.sh $(CONDRIVE) usr/tests/xfs-console.script \
	    $(BUILD)/test-xfs-serial.log $(QEMU) \
	    $(call QEMU_ROOT_FLAGS,$(XFS_TEST_DIR)/root.img) -cdrom $(BOOT_ISO) \
	    -drive file=$(XFS_TEST_DIR)/v4.img,if=none,id=vd1,format=raw \
	    -device virtio-blk-pci,drive=vd1,disable-legacy=on \
	    -drive file=$(XFS_TEST_DIR)/v5.img,if=none,id=vd2,format=raw \
	    -device virtio-blk-pci,drive=vd2,disable-legacy=on \
	    -drive file=$(XFS_TEST_DIR)/recover.img,if=none,id=vd3,format=raw \
	    -device virtio-blk-pci,drive=vd3,disable-legacy=on \
	    -drive file=$(XFS_TEST_DIR)/writer.img,if=none,id=vd4,format=raw \
	    -device virtio-blk-pci,drive=vd4,disable-legacy=on \
	    -drive file=$(XFS_TEST_DIR)/v4-4k.img,if=none,id=xfs4k,format=raw \
	    -device nvme,serial=belka-xfs,id=xfsnvme \
	    -device nvme-ns,bus=xfsnvme,drive=xfs4k,logical_block_size=4096,physical_block_size=4096 \
	    -drive file=$(XFS_TEST_DIR)/writer-4k.img,if=none,id=writer4k,format=raw \
	    -device nvme-ns,bus=xfsnvme,drive=writer4k,nsid=2,logical_block_size=4096,physical_block_size=4096
	cd $(XFS_TEST_DIR) && sha256sum -c preboot.sha
	$(XFS_REPAIR_CMD) -n -f $(XFS_TEST_DIR)/recover.img
	XFS_DB=$(XFS_DB_CMD) XFS_REPAIR=$(XFS_REPAIR_CMD) XFS_LOGPRINT=$(XFS_LOGPRINT_CMD) \
	    sh tools/xfs-writer-check.sh $(XFS_TEST_DIR)/writer.img \
	    /small/hello core.mode 0100751 /small/hello core.uid 12 \
	    /small/hello core.gid 34 /node core.mode 040700 \
	    /small/hello core.size 18 /data/extents core.size 193849 \
	    /data/prealloc core.size 6 /data/prealloc core.nblocks 1 \
	    /data/prealloc core.nextents 1 /small/new core.mode 0100644 \
	    /small/new core.size 14 /small/new core.uid 0 \
	    /small core.size 4096 /small core.nextents 1 /small core.nlinkv2 4 \
	    /small/tree/sub core.mode 040755 /small/tree/sub/f core.size 6 \
	    /small/tree core.nlinkv2 3 /small/new core.nlinkv2 2 \
	    /small/tree/sub/moved core.size 14 \
	    /small/big/f core.nlinkv2 39 /small/from-leaf core.size 5 \
	    /data/btree core.format 3 /data/btree core.size 1228800 \
	    /data/btree core.nextents 280 /data/btree core.nblocks 282 \
	    /many core.nlinkv2 2 /many/f-99 core.size 3 \
	    /small/local-moved core.format 1 /small/local-moved core.size 5 \
	    /small/remote-new core.format 2 /small/remote-new core.size 205 \
	    /grown-node core.nblocks 7
	XFS_DB=$(XFS_DB_CMD) XFS_REPAIR=$(XFS_REPAIR_CMD) XFS_LOGPRINT=$(XFS_LOGPRINT_CMD) \
	    sh tools/xfs-writer-check.sh $(XFS_TEST_DIR)/writer-4k.img \
	    /small/hello core.mode 0100640 /small/hello core.uid 56 \
	    /small/hello core.gid 78 /small/hello core.size 16 \
	    /data/extents core.size 0 /data/extents core.nblocks 0 \
	    /data/prealloc core.nextents 3 /data/prealloc core.nblocks 5 \
	    /small/new4k core.size 5 /small/new4k core.nblocks 1 \
	    /small/e4k core.mode 040755 /small/e4k/x core.size 0 \
	    /small/e4k core.nlinkv2 2 /small/y4k core.nlinkv2 2 \
	    /data/btree core.format 2 /data/btree core.size 0 \
	    /data/btree core.nblocks 0 /data/btree core.nextents 0 \
	    /small/s7/f-12 core.size 3 /small/s7 core.nlinkv2 2
	XFS_DB=$(XFS_DB_CMD) XFS_REPAIR=$(XFS_REPAIR_CMD) XFS_LOGPRINT=$(XFS_LOGPRINT_CMD) \
	    sh tools/xfs-crash-test.sh $(CONDRIVE) $(XFS_TEST_DIR) $(QEMU) \
	    $(call QEMU_ROOT_FLAGS,$(XFS_TEST_DIR)/root.img) -cdrom $(BOOT_ISO)
	$(E2FSCK) -fn $(XFS_TEST_DIR)/root.img

# Optional stock-kernel check. Use the test-xfs writer images as inputs
# and a V4-capable installed Linux kernel and modules for the other guest.
.PHONY: test-xfs-interop
test-xfs-interop: test-xfs
	MKFS_XFS=$(MKFS_XFS) XFS_DB=$(XFS_DB_CMD) XFS_REPAIR=$(XFS_REPAIR_CMD) XFS_LOGPRINT=$(XFS_LOGPRINT_CMD) \
	    sh tools/xfs-interop.sh $(CONDRIVE) $(XFS_TEST_DIR) $(QEMU) \
	    $(call QEMU_ROOT_FLAGS,$(XFS_TEST_DIR)/interop/root.img) -cdrom $(BOOT_ISO)

# Copy between native and stock images through the guest VFS and pax.
XFS_MIGRATE_DIR := $(BUILD)/xfs-migration
.PHONY: test-xfs-migration
test-xfs-migration: xfs-native-tools $(BOOT_ISO) $(ROOT_DEPS) $(CONDRIVE) \
                    $(LIBC_DBGDIR)/xfsmigtime-static \
                    tools/xfs-migration-test.sh usr/tests/xfs-migration.script \
                    usr/tests/xfs-migration.sh
	@mkdir -p $(XFS_MIGRATE_DIR)
	sh tools/mkroot.sh $(XFS_MIGRATE_DIR)/root.img $(SYS_DIR) $(LIBC_SODIR)
	printf '%s\n' 'write $(LIBC_DBGDIR)/xfsmigtime-static /usr/tests/xfsmigtime' \
	    'write usr/tests/xfs-migration.sh /usr/tests/xfs-migration.sh' | \
	    $(DEBUGFS) -w -f - $(XFS_MIGRATE_DIR)/root.img
	MKFS_XFS=$(MKFS_XFS) XFS_REPAIR=$(XFS_REPAIR_CMD) \
	    sh tools/xfs-migration-test.sh $(CONDRIVE) $(XFS_MIGRATE_DIR) \
	    $(XFS_MKFS_NATIVE) $(XFS_LOGCHECK) $(QEMU) \
	    $(call QEMU_ROOT_FLAGS,$(XFS_MIGRATE_DIR)/root.img) -cdrom $(BOOT_ISO)

# A panic shown on a display a user-mode driver lent the console: the
# normal root image, booted from the normal ISO (no debugexit, so the
# kernel stays halted after it), with QEMU's RV100 beside the standard
# VGA; usr/tests/gpupanic.script logs in, starts rv100d and panics with
# uadmin A_DUMP, and tools/gpupanic-test.sh takes a picture of the
# RV100's screen (1280x800, its display's preferred mode), which
# tools/fbcheck finds the console on.
FBCHECK         := build/tools/fbcheck
ROOT_GPU_IMG    := build/root-gpupanic-$(TOOLCHAIN)$(LDSUFFIX).img

$(FBCHECK): tools/fbcheck.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -Wall -o $@ tools/fbcheck.c

test-gpupanic: $(ISO) $(ROOT_DEPS) $(CONDRIVE) $(FBCHECK) \
                usr/tests/gpupanic.script tools/gpupanic-test.sh
	sh tools/mkroot.sh $(ROOT_GPU_IMG) $(SYS_DIR) $(LIBC_SODIR)
	sh tools/gpupanic-test.sh $(CONDRIVE) $(FBCHECK) \
	    usr/tests/gpupanic.script $(BUILD)/test-gpupanic-serial.log \
	    $(BUILD)/test-gpupanic.ppm 1280 800 \
	    $(QEMU) $(call QEMU_ROOT_FLAGS,$(ROOT_GPU_IMG)) -cdrom $(ISO) \
	    -vga std -device pcie-root-port,id=rp4,chassis=4,slot=4 \
	    -device ati-vga,model=rv100,bus=rp4,id=gpu

AUDIOCHECK      := $(BUILD)/check-audio

$(AUDIOCHECK): tools/check-audio.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -std=c99 -O2 -Wall -Wextra -o $@ $<

# Exercise both audio controllers without depending on a host sound server.
# The HDA has three codecs: a line out and a speaker, which both play,
# and between them a line out and line in on a backend that can record
# (silence), for the recording device. The AC'97 plays to a file, which
# cannot record, so a second boot checks its recording on that backend.
test-audio: $(AUDIO_ISO) $(AUDIO_REC_ISO) $(AUDIOCHECK)
	rm -f $(BUILD)/test-ac97.wav $(BUILD)/test-hda.wav \
	    $(BUILD)/test-hda2.wav $(BUILD)/test-usbaudio.wav
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),60)" \
	QEMU_EXPECT="ac97: tone complete$$(printf '\nhda: tone complete\nuaudio: tone complete')" \
	    sh tools/qemu-test.sh pass $(BUILD)/test-audio-serial.log \
	    $(QEMU) $(QEMU_BASE) -display none -cdrom $(AUDIO_ISO) \
	    -audiodev wav,id=ac97audio,path=$(BUILD)/test-ac97.wav,out.frequency=48000 \
	    -device AC97,audiodev=ac97audio \
	    -audiodev wav,id=hdaudio,path=$(BUILD)/test-hda.wav,out.frequency=48000 \
	    -device $(QEMU_HDA),id=hda \
	    -device hda-output,bus=hda.0,audiodev=hdaudio \
	    -audiodev none,id=hdain -device hda-duplex,bus=hda.0,audiodev=hdain \
	    -audiodev wav,id=hdaudio2,path=$(BUILD)/test-hda2.wav,out.frequency=48000 \
	    -device hda-micro,bus=hda.0,audiodev=hdaudio2 \
	    -audiodev wav,id=usbaudio,path=$(BUILD)/test-usbaudio.wav,out.frequency=48000 \
	    -device qemu-xhci,id=audioxhci $(QEMU_USB_AUDIO)
	$(AUDIOCHECK) $(BUILD)/test-ac97.wav $(BUILD)/test-hda.wav \
	    $(BUILD)/test-hda2.wav $(BUILD)/test-usbaudio.wav
	QEMU_TIMEOUT="$(if $(QEMU_TIMEOUT),$(QEMU_TIMEOUT),60)" \
	QEMU_EXPECT="ac97: tone complete$$(printf '\nac97-in: capture complete')" \
	    sh tools/qemu-test.sh pass $(BUILD)/test-audio-rec-serial.log \
	    $(QEMU) $(QEMU_BASE) -display none -cdrom $(AUDIO_REC_ISO) \
	    -audiodev none,id=ac97rec -device AC97,audiodev=ac97rec

test-all: test test-fault test-apfault test-stack test-uaf test-reboot test-boot test-console test-sysinstall \
          test-gpupanic test-audio

clean:
	rm -rf $(BUILD)

distclean:
	rm -rf build
