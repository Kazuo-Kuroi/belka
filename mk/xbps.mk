# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# xbps (contrib/xbps), the package manager for /opt, without its
# configure script and without OpenSSL: hashes are libsig's (through
# usr/lib/compat/xbps/openssl/sha.h), and libfetch has no TLS, so it
# fetches by HTTP, FTP and from files. Signatures are ed25519, libsig's
# too (usr/lib/compat/xbps/sig.c and sign.c).
#
# libxbps is linked into each program, with libarchive.

XBPS            := contrib/xbps
XBPS_OBJ        := $(SYS_OBJ)/xbps
XBPS_LIB        := $(SYS_DIR)/libxbps.a
XBPS_COMPAT     := usr/lib/compat/xbps
XBPS_VERSION    := 0.60.7
XBPS_NAMES      := alternatives checkvers create dgraph digest fbulk fetch \
                   install pkgdb query reconfigure remove rindex uhelper
XBPS_PROGS      := $(addprefix $(SYS_DIR)/xbps-,$(XBPS_NAMES))

XBPS_LIB_SRCS   := $(filter-out $(XBPS)/lib/verifysig.c, \
                   $(wildcard $(XBPS)/lib/*.c $(XBPS)/lib/external/*.c \
                   $(XBPS)/lib/compat/*.c $(XBPS)/lib/fetch/*.c \
                   $(XBPS)/lib/portableproplib/*.c))
XBPS_LIB_OBJS   := $(patsubst $(XBPS)/%.c,$(XBPS_OBJ)/%.o,$(XBPS_LIB_SRCS)) \
                   $(XBPS_OBJ)/compat/sig.o

# /opt's side of the file system hierarchy (doc/design/hierarchy.md).
# xbps puts its root directory before each of these paths. Without
# HAVE_FDATASYNC it uses fsync: libc's fdatasync has no call under it yet.
XBPS_CFLAGS     := -I$(XBPS_OBJ)/include -I$(XBPS_OBJ)/fetch \
                   -I$(XBPS)/include -I$(XBPS)/lib/fetch \
                   -I$(XBPS)/lib/portableproplib \
                   -I$(XBPS)/lib/portableproplib/prop -I$(XBPS_COMPAT) \
                   $(SIG_INC) -I$(LA)/libarchive -I$(ZLIB) \
                   $(IMPORT_CFLAGS) $(NOT_LINUX) \
                   -DXBPS_SYSCONF_PATH='"/etc/opt/xbps.d"' \
                   -DXBPS_SYSDEFCONF_PATH='"/usr/share/xbps.d"' \
                   -DXBPS_META_PATH='"var/opt/xbps"' \
                   -DXBPS_CACHE_PATH='"var/opt/xbps/cache"' \
                   -DXBPS_VERSION='"$(XBPS_VERSION)"' \
                   -DXBPS_GIT='"b8345365"' \
                   -D'UNUSED=__attribute__((__unused__))' \
                   -DHAVE_VASPRINTF -DHAVE_STRCASESTR -DHAVE_STRLCPY \
                   -DHAVE_STRLCAT -DHAVE_CLOCK_GETTIME \
                   -DHAVE_ATOMICS -DFTP_COMBINE_CWDS -DINET6

XBPS_GEN        := $(XBPS_OBJ)/include/xbps.h $(XBPS_OBJ)/fetch/ftperr.h \
                   $(XBPS_OBJ)/fetch/httperr.h
XBPS_HDRS       := mk/xbps.mk $(XBPS_GEN) $(SIG_HDRS) \
                   $(shell find $(XBPS) -name '*.h') \
                   $(wildcard $(XBPS_COMPAT)/*.h $(XBPS_COMPAT)/openssl/*.h) \
                   $(LA)/libarchive/archive.h $(LA)/libarchive/archive_entry.h

$(XBPS_OBJ)/include/xbps.h: $(XBPS)/include/xbps.h.in
	@mkdir -p $(dir $@)
	sed -e 's|@@VERSION@@|$(XBPS_VERSION)|g' $< > $@
$(XBPS_OBJ)/fetch/ftperr.h: $(XBPS)/lib/fetch/ftp.errors
	@mkdir -p $(dir $@)
	sh $(XBPS)/lib/fetch/errlist.sh ftp_errlist FTP $< > $@
$(XBPS_OBJ)/fetch/httperr.h: $(XBPS)/lib/fetch/http.errors
	@mkdir -p $(dir $@)
	sh $(XBPS)/lib/fetch/errlist.sh http_errlist HTTP $< > $@

$(XBPS_OBJ)/%.o: $(XBPS)/%.c $(XBPS_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(XBPS_CFLAGS) -c -o $@ $<
$(XBPS_OBJ)/compat/%.o: $(XBPS_COMPAT)/%.c $(XBPS_HDRS) $(MLIBC) \
                $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(XBPS_CFLAGS) -I$(XBPS)/bin/xbps-rindex -c -o $@ $<

# Made anew each time: ar would keep the members of sources now gone.
$(XBPS_LIB): $(XBPS_LIB_OBJS)
	ar rcs $@.new $^
	mv $@.new $@

# Each program's sources are its directory's, and what it takes of
# xbps-install's.
XBPS_SHARED_fetch   := fetch_cb.c
XBPS_SHARED_uhelper := fetch_cb.c
XBPS_SHARED_query   := util.c
XBPS_SHARED_remove  := question.c util.c transaction.c
XBPS_EXTRA_rindex   := $(XBPS_OBJ)/compat/sign.o
XBPS_LIBS       := $(XBPS_LIB) $(LA_LIBS) $(SIG_LIB)

xbps_objs       = $(patsubst $(XBPS)/%.c,$(XBPS_OBJ)/%.o, \
                  $(filter-out %/sign.c,$(wildcard $(XBPS)/bin/xbps-$(1)/*.c)) \
                  $(addprefix $(XBPS)/bin/xbps-install/,$(XBPS_SHARED_$(1)))) \
                  $(XBPS_EXTRA_$(1))

define XBPS_PROG
$$(SYS_DIR)/xbps-$(1): $$(call xbps_objs,$(1)) $$(XBPS_LIBS) $$(SYS_DYNDEPS)
	$$(call SYS_DYNLINK,$$(call xbps_objs,$(1)) $$(XBPS_LIBS))
endef
$(foreach name,$(XBPS_NAMES),$(eval $(call XBPS_PROG,$(name))))

.PHONY: xbps-progs
xbps-progs: $(XBPS_PROGS)
