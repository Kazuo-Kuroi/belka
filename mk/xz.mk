# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# XZ Utils 5.8.5 (contrib/xz): liblzma.a, for libarchive, and xz,
# without its configure or CMake build; configured by
# usr/lib/compat/xz/config.h.
#
# The host GCC says __linux__ and Clang's ELF target names no system, so
# both are told the same: a Unix, Belka, not Linux (as dhcpcd is).

NOT_LINUX       := -U__linux__ -U__linux -Ulinux -U__gnu_linux__ -D__unix__=1 \
                   -D__belka__

XZ              := contrib/xz/src
XZ_OBJ          := $(SYS_OBJ)/xz
LZMA_LIB        := $(SYS_DIR)/liblzma.a
LZMA_INC        := $(XZ)/liblzma/api
# Every liblzma source but the small CRCs (the fast ones are used) and
# the programs that generate its tables.
LZMA_SRCS       := $(filter-out %_small.c %_tablegen.c %/crc_clmul_consts_gen.c, \
                   $(wildcard $(XZ)/liblzma/*/*.c)) \
                   $(addprefix $(XZ)/common/,tuklib_physmem.c tuklib_cgroup.c \
                   tuklib_cpucores.c)
LZMA_OBJS       := $(patsubst $(XZ)/%.c,$(XZ_OBJ)/%.o,$(LZMA_SRCS))
XZ_PROG_SRCS    := $(wildcard $(XZ)/xz/*.c) \
                   $(addprefix $(XZ)/common/,tuklib_open_stdxxx.c \
                   tuklib_progname.c tuklib_exit.c tuklib_mbstr_fw.c \
                   tuklib_mbstr_nonprint.c tuklib_mbstr_width.c \
                   tuklib_mbstr_wrap.c)
XZ_PROG_OBJS    := $(patsubst $(XZ)/%.c,$(XZ_OBJ)/prog/%.o,$(XZ_PROG_SRCS))
XZ_CFLAGS       := $(IMPORT_CFLAGS) $(NOT_LINUX) -DHAVE_CONFIG_H -Iusr/lib/compat/xz \
                   -I$(XZ)/common -I$(LZMA_INC)
LZMA_CFLAGS     := $(XZ_CFLAGS) $(addprefix -I$(XZ)/liblzma/,common check \
                   lz rangecoder lzma delta simple) -DTUKLIB_SYMBOL_PREFIX=lzma_
XZ_HDRS         := $(shell find $(XZ) -name '*.h') usr/lib/compat/xz/config.h

$(XZ_OBJ)/%.o: $(XZ)/%.c $(XZ_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(LZMA_CFLAGS) -c -o $@ $<

$(XZ_OBJ)/prog/%.o: $(XZ)/%.c $(XZ_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(XZ_CFLAGS) -DLOCALEDIR='"/usr/share/locale"' -c -o $@ $<

$(LZMA_LIB): $(LZMA_OBJS)
	rm -f $@
	ar rcs $@ $^

$(SYS_DIR)/xz: $(XZ_PROG_OBJS) $(LZMA_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(XZ_PROG_OBJS) $(LZMA_LIB))
