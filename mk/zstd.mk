# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# Zstandard 1.6.0 (contrib/zstd), under its BSD licence: libzstd.a, for
# libarchive, and zstd, without its make or CMake build. Threads on;
# no legacy formats (lib/legacy is not imported) and no assembly (the
# C Huffman decoder instead of huf_decompress_amd64.S). Its xxHash is
# renamed into ZSTD_, as upstream's build does, beside libarchive's.
# Built as a Unix that is not Linux with either compiler (see mk/xz.mk),
# with programs/util.c counting processors through sysconf on Belka.

ZSTD            := contrib/zstd
ZSTD_OBJ        := $(SYS_OBJ)/zstd
ZSTD_LIB        := $(SYS_DIR)/libzstd.a
ZSTD_INC        := $(ZSTD)/lib
ZSTD_LIB_SRCS   := $(wildcard $(addprefix $(ZSTD)/lib/,common/*.c compress/*.c \
                   decompress/*.c dictBuilder/*.c))
ZSTD_LIB_OBJS   := $(patsubst $(ZSTD)/%.c,$(ZSTD_OBJ)/%.o,$(ZSTD_LIB_SRCS))
ZSTD_PROG_OBJS  := $(patsubst $(ZSTD)/%.c,$(ZSTD_OBJ)/%.o, \
                   $(wildcard $(ZSTD)/programs/*.c))
ZSTD_CFLAGS     := $(IMPORT_CFLAGS) $(NOT_LINUX) -DZSTD_MULTITHREAD \
                   -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -DXXH_NAMESPACE=ZSTD_ \
                   -I$(ZSTD)/lib -I$(ZSTD)/lib/common
ZSTD_HDRS       := $(shell find $(ZSTD) -name '*.h')

$(ZSTD_OBJ)/%.o: $(ZSTD)/%.c $(ZSTD_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(ZSTD_CFLAGS) -c -o $@ $<

$(ZSTD_LIB): $(ZSTD_LIB_OBJS)
	rm -f $@
	ar rcs $@ $^

$(SYS_DIR)/zstd: $(ZSTD_PROG_OBJS) $(ZSTD_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(ZSTD_PROG_OBJS) $(ZSTD_LIB))
