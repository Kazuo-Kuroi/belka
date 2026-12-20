# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# libarchive 3.8.11 (contrib/libarchive): libarchive.a, for xbps, and
# bsdtar, without libarchive's configure or CMake build. Configured by
# usr/lib/compat/libarchive/config.h; gzip through zlib, the other
# compressors through their programs when Belka has them.

LA              := contrib/libarchive
LA_OBJ          := $(SYS_OBJ)/libarchive
LA_LIB          := $(SYS_DIR)/libarchive.a
# Every library source but Windows' (not imported) and the platform
# ACL back ends, which Belka has no ACLs for.
LA_SRCS         := $(filter-out $(LA)/libarchive/archive_disk_acl_%.c, \
                   $(wildcard $(LA)/libarchive/*.c))
LA_OBJS         := $(patsubst $(LA)/libarchive/%.c,$(LA_OBJ)/%.o,$(LA_SRCS))
LAFE_OBJS       := $(patsubst $(LA)/libarchive_fe/%.c,$(LA_OBJ)/fe/%.o, \
                   $(wildcard $(LA)/libarchive_fe/*.c))
BSDTAR_OBJS     := $(patsubst $(LA)/tar/%.c,$(LA_OBJ)/tar/%.o, \
                   $(wildcard $(LA)/tar/*.c))
LA_CFLAGS       := $(IMPORT_CFLAGS) -DHAVE_CONFIG_H \
                   -Iusr/lib/compat/libarchive -I$(LA)/libarchive \
                   -I$(LA)/libarchive_fe -I$(ZLIB)
LA_HDRS         := $(wildcard $(LA)/libarchive/*.h $(LA)/libarchive_fe/*.h \
                   $(LA)/tar/*.h) usr/lib/compat/libarchive/config.h \
                   $(wildcard $(ZLIB)/*.h)

$(LA_OBJ)/%.o: $(LA)/libarchive/%.c $(LA_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(LA_CFLAGS) -c -o $@ $<

$(LA_OBJ)/fe/%.o: $(LA)/libarchive_fe/%.c $(LA_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(LA_CFLAGS) -c -o $@ $<

$(LA_OBJ)/tar/%.o: $(LA)/tar/%.c $(LA_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(LA_CFLAGS) -c -o $@ $<

$(LA_LIB): $(LA_OBJS)
	rm -f $@
	ar rcs $@ $^

$(SYS_DIR)/bsdtar: $(BSDTAR_OBJS) $(LAFE_OBJS) $(LA_LIB) $(ZLIB_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(BSDTAR_OBJS) $(LAFE_OBJS) $(LA_LIB) $(ZLIB_LIB))
