# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# libsig (usr/lib/libsig): ed25519 signatures of files in signify's
# formats, for sysinstall and xbps. In the archive with it: Monocypher's
# Ed25519 (contrib/monocypher), and OpenBSD's SHA-2 (<sha2.h>), with
# its File, Data and End functions, and bcrypt_pbkdf (contrib/openbsd).
#
# signify(1), OpenBSD's, is built over it: what it expects of OpenBSD
# is in usr/lib/compat/openbsd. It keeps its own reading of the
# formats, so that each checks the other (usr/tests/signify.sh).

MONO            := contrib/monocypher/src
OB              := contrib/openbsd
SIG_OBJ         := $(SYS_OBJ)/libsig
SIG_LIB         := $(SYS_DIR)/libsig.a
SIG_INC         := -Iusr/lib/libsig -I$(MONO) -I$(MONO)/optional \
                   -Icontrib/openbsd/include

SIG_OWN_OBJS    := $(patsubst usr/lib/libsig/%.c,$(SIG_OBJ)/%.o, \
                   $(wildcard usr/lib/libsig/*.c))
SIG_MONO_OBJS   := $(SIG_OBJ)/mono/monocypher.o \
                   $(SIG_OBJ)/mono/optional/monocypher-ed25519.o
SIG_OB_OBJS     := $(addprefix $(SIG_OBJ)/openbsd/,lib/libc/hash/sha256.o \
                   lib/libc/hash/sha512.o lib/libc/crypt/blowfish.o \
                   lib/libutil/bcrypt_pbkdf.o)
SIG_HL_OBJS     := $(SIG_OBJ)/sha256hl.o $(SIG_OBJ)/sha512hl.o \
                   $(SIG_OBJ)/sha512_256hl.o
SIGNIFY_OBJS    := $(addprefix $(SIG_OBJ)/openbsd/,usr.bin/signify/signify.o \
                   usr.bin/signify/zsig.o lib/libutil/ohash.o \
                   lib/libc/gen/readpassphrase.o) $(SIG_OBJ)/compat-openbsd.o

SIG_HDRS        := $(wildcard usr/lib/libsig/*.h usr/lib/compat/openbsd/*.h \
                   $(MONO)/*.h $(MONO)/optional/*.h $(OB)/include/*.h \
                   $(OB)/lib/libutil/*.h $(OB)/usr.bin/signify/*.h)

# OpenBSD's directories come before the compat library's, whose <util.h>
# is NetBSD's. Without __amd64__ the hashes are C throughout: OpenBSD's
# assembly for them is not imported.
OB_CFLAGS       := -Iusr/lib/compat/openbsd -I$(OB)/include \
                   -I$(OB)/lib/libutil -I$(OB)/usr.bin/signify \
                   $(IMPORT_CFLAGS) -U__amd64__ \
                   -include usr/lib/compat/openbsd/openbsd.h \
                   -Wno-pointer-sign

$(SIG_OBJ)/%.o: usr/lib/libsig/%.c $(SIG_HDRS) $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OWN_CFLAGS) $(SIG_INC) -c -o $@ $<

$(SIG_OBJ)/mono/%.o: $(MONO)/%.c $(SIG_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(IMPORT_CFLAGS) -I$(MONO) -c -o $@ $<

$(SIG_OBJ)/openbsd/%.o: $(OB)/%.c $(SIG_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OB_CFLAGS) -c -o $@ $<

# Each hash's File, Data and End, from the template, as OpenBSD's
# makefile makes them.
$(SIG_OBJ)/%hl.c: $(OB)/lib/libc/hash/helper.c
	@mkdir -p $(dir $@)
	hash=$$(echo $* | tr a-z A-Z); \
	sed -e 's/hashinc/sha2.h/g' -e 's/HASH_CTX/SHA2_CTX/g' \
	    -e "s/HASH/$$hash/g" $< > $@
$(SIG_HL_OBJS): $(SIG_OBJ)/%hl.o: $(SIG_OBJ)/%hl.c $(SIG_HDRS) $(MLIBC) \
                $(COMPAT_HDRS)
	$(LIBC_CC) $(OB_CFLAGS) -c -o $@ $<

$(SIG_LIB): $(SIG_OWN_OBJS) $(SIG_MONO_OBJS) $(SIG_OB_OBJS) $(SIG_HL_OBJS)
	ar rcs $@ $^

$(SIG_OBJ)/compat-openbsd.o: usr/lib/compat/openbsd/openbsd.c $(SIG_HDRS) \
                $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OB_CFLAGS) $(SIG_INC) -c -o $@ $<

$(SYS_DIR)/signify: $(SIGNIFY_OBJS) $(SIG_LIB) $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$(SIGNIFY_OBJS) $(SIG_LIB))

# Its test program: known answers, and signing and verifying for
# usr/tests/signify.sh to set against signify. Static, as sysinstall is.
$(SYS_OBJ)/pksigtest.o: usr/tests/pksigtest.c $(SIG_HDRS) $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OWN_CFLAGS) $(SIG_INC) -c -o $@ $<
$(SYS_DIR)/pksigtest: $(SYS_OBJ)/pksigtest.o $(SIG_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(SYS_OBJ)/pksigtest.o $(SIG_LIB))
