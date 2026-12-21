# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-21
# SPDX-License-Identifier: MIT
#
# sysinstall (usr/sbin/sysinstall), the base system's filesets: static,
# for /sbin. Signatures and hashes are libsig's, archives libarchive's,
# and fetching is libfetch's, from xbps's library.

SYSINST_OBJ     := $(SYS_OBJ)/sysinstall
SYSINST_OBJS    := $(patsubst usr/sbin/sysinstall/%.c,$(SYSINST_OBJ)/%.o, \
                   $(wildcard usr/sbin/sysinstall/*.c))

$(SYSINST_OBJ)/%.o: usr/sbin/sysinstall/%.c \
                $(wildcard usr/sbin/sysinstall/*.h) $(XBPS_HDRS) $(MLIBC) \
                mk/sysinstall.mk
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OWN_CFLAGS) $(SIG_INC) -I$(XBPS)/lib/fetch \
	    -I$(LA)/libarchive -c -o $@ $<
$(SYS_DIR)/sysinstall: $(SYSINST_OBJS) $(XBPS_LIBS) $(SYS_DEPS)
	$(call SYS_LINK,$(SYSINST_OBJS) $(XBPS_LIBS))
