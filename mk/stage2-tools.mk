# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-02
# SPDX-License-Identifier: MIT

STAGE2_IMPORT_CFLAGS := $(filter-out $(COMPAT_INC),$(IMPORT_CFLAGS))

# Original standalone utilities.
$(SYS_OBJ)/time.o: usr/bin/time/time.c $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OWN_CFLAGS) -c -o $@ $<
$(SYS_DIR)/time: $(SYS_OBJ)/time.o $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$<)

$(SYS_OBJ)/c99.o: usr/bin/c99/c99.c $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OWN_CFLAGS) -c -o $@ $<
$(SYS_DIR)/c99: $(SYS_OBJ)/c99.o $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$<)

$(SYS_OBJ)/liby/%.o: usr/lib/liby/%.c $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OWN_CFLAGS) -c -o $@ $<
$(SYS_DIR)/liby.a: $(SYS_OBJ)/liby/main.o $(SYS_OBJ)/liby/yyerror.o
	rm -f $@
	$(AR) rcs $@ $^

# FreeBSD's vendor versions. Compile the magic database with the
# matching host tool. The PIC zlib is the same in-tree source as libz.a.
FILE_SRC := contrib/file/src
FILE_OBJ := $(SYS_OBJ)/file
FILE_HDR := $(FILE_OBJ)/magic.h
FILE_CONF := usr/bin/file/config.h
FILE_INC := -Icontrib/file/src -Iusr/bin/file -I$(FILE_OBJ) \
            -DHAVE_CONFIG_H -DMAGIC='"/usr/share/misc/magic"'
FILE_SRCS := apprentice apptype ascmagic buffer cdf cdf_time compress der \
             encoding fmtcheck fsmagic funcs is_csv is_json is_simh is_tar \
             magic print readcdf readelf seccomp softmagic
FILE_OBJS := $(addprefix $(FILE_OBJ)/,$(addsuffix .o,$(FILE_SRCS)))
FILE_ZOBJS := $(addprefix $(FILE_OBJ)/zlib/,$(addsuffix .o,$(ZLIB_SRCS)))
FILE_MAGIC := contrib/file/magic/Header contrib/file/magic/Localstuff \
              $(sort $(wildcard contrib/file/magic/Magdir/[a-z]*))
FILE_MKMAGIC := build/tools/mkmagic
FILE_MAN := $(SYS_DIR)/file.1 $(SYS_DIR)/libmagic.3 $(SYS_DIR)/magic.5

$(FILE_HDR): $(FILE_SRC)/magic.h.in $(FILE_CONF)
	@mkdir -p $(dir $@)
	sed -e 's/X.YY/546/g' $< > $@

$(FILE_OBJ)/%.o: $(FILE_SRC)/%.c $(FILE_HDR) $(FILE_CONF) \
                 $(wildcard $(FILE_SRC)/*.h) mk/stage2-tools.mk $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(STAGE2_IMPORT_CFLAGS) -U__linux__ $(FILE_INC) -I$(ZLIB) -fPIC -fvisibility=hidden -c -o $@ $<

$(FILE_OBJ)/zlib/%.o: $(ZLIB)/%.c $(wildcard $(ZLIB)/*.h) mk/stage2-tools.mk $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(STAGE2_IMPORT_CFLAGS) -I$(ZLIB) -fPIC -fvisibility=hidden -c -o $@ $<

$(SYS_DIR)/libmagic.so.1: $(FILE_OBJS) $(FILE_ZOBJS) $(SYS_DYNDEPS)
	$(call LINK_SHARED,libmagic.so.1) $(FILE_OBJS) $(FILE_ZOBJS) \
	    $(SYSLIB)/libc.so $(LIBC_RTLIB)

$(SYS_DIR)/file: $(FILE_OBJ)/file.o $(SYS_DIR)/libmagic.so.1 $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$< $(SYS_DIR)/libmagic.so.1)

FILE_HOST_SRCS := $(addprefix $(FILE_SRC)/,apprentice.c cdf_time.c encoding.c \
                  fmtcheck.c funcs.c magic.c print.c)
$(FILE_MKMAGIC): $(FILE_HOST_SRCS) $(FILE_HDR) $(FILE_CONF) $(wildcard $(FILE_SRC)/*.h)
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -D_GNU_SOURCE -DCOMPILE_ONLY $(FILE_INC) -o $@ $(FILE_HOST_SRCS)

$(FILE_OBJ)/magic: $(FILE_MAGIC)
	@mkdir -p $(dir $@)
	cat $^ > $@

$(FILE_OBJ)/magic.mgc: $(FILE_OBJ)/magic $(FILE_MKMAGIC)
	cd $(FILE_OBJ) && $(abspath $(FILE_MKMAGIC)) magic

$(SYS_DIR)/file.1: contrib/file/doc/file.man $(FILE_CONF)
$(SYS_DIR)/libmagic.3: contrib/file/doc/libmagic.man $(FILE_CONF)
$(SYS_DIR)/magic.5: contrib/file/doc/magic.man $(FILE_CONF)
$(FILE_MAN):
	@mkdir -p $(dir $@)
	sed -e 's/__FSECTION__/5/g' -e 's/__CSECTION__/1/g' \
	    -e 's/__VERSION__/5.46/g' -e 's,__MAGIC__,/usr/share/misc/magic,g' $< > $@

# The FreeBSD bc engine has its own reader, so editline is unnecessary.
BC_SRC := contrib/bc
BC_OBJ := $(SYS_OBJ)/bc
BC_GEN := build/tools/bc-strgen
BC_VERSION := $(shell cat $(BC_SRC)/VERSION.txt)
BC_SRCS := args bc bc_lex bc_parse data file lang lex main num opt parse \
           program read vector vm
BC_OBJS := $(addprefix $(BC_OBJ)/,$(addsuffix .o,$(BC_SRCS))) \
           $(BC_OBJ)/bc_help.o $(BC_OBJ)/lib.o
BC_CFLAGS := -I$(BC_SRC)/include -DMAINEXEC=bc -DVERSION=$(BC_VERSION) \
             -DBC_ENABLED=1 -DDC_ENABLED=0 -DBC_ENABLE_NLS=0 \
             -DBC_ENABLE_HISTORY=0 -DBC_ENABLE_EDITLINE=0 \
             -DBC_ENABLE_LIBRARY=0 -DBC_ENABLE_EXTRA_MATH=0 \
             -DBC_DEFAULT_BANNER=0 -DBC_DEFAULT_DIGIT_CLAMP=0 \
             -DBC_DEFAULT_EXPR_EXIT=1 -DBC_DEFAULT_PROMPT=0 \
             -DBC_DEFAULT_SIGINT_RESET=1 -DBC_DEFAULT_TTY_MODE=1 \
             -DBUILD_TYPE=N -DNDEBUG

$(BC_GEN): $(BC_SRC)/gen/strgen.c $(wildcard $(BC_SRC)/include/*.h)
	@mkdir -p $(dir $@)
	$(HOSTCC) -O2 -I$(BC_SRC)/include -o $@ $<

$(BC_OBJ)/lib.c: $(BC_SRC)/gen/lib.bc $(BC_GEN)
	@mkdir -p $(dir $@)
	$(BC_GEN) $< $@ 0 bc_lib bc_lib_name "" 1

$(BC_OBJ)/bc_help.c: $(BC_SRC)/gen/bc_help.txt $(BC_GEN)
	@mkdir -p $(dir $@)
	$(BC_GEN) $< $@ 0 bc_help "" "" 0

$(BC_OBJ)/%.o: $(BC_SRC)/src/%.c $(wildcard $(BC_SRC)/include/*.h) $(BC_SRC)/VERSION.txt mk/stage2-tools.mk $(MLIBC)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(STAGE2_IMPORT_CFLAGS) -U__linux__ $(BC_CFLAGS) -c -o $@ $<

$(BC_OBJ)/bc_help.o $(BC_OBJ)/lib.o: $(BC_OBJ)/%.o: $(BC_OBJ)/%.c $(MLIBC)
	$(LIBC_CC) $(STAGE2_IMPORT_CFLAGS) $(BC_CFLAGS) -c -o $@ $<

$(SYS_DIR)/bc: $(BC_OBJS) $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$(BC_OBJS))

STAGE2_TOOLS := $(addprefix $(SYS_DIR)/,time c99 file libmagic.so.1 bc) \
                $(FILE_HDR) $(FILE_OBJ)/magic $(FILE_OBJ)/magic.mgc $(FILE_MAN)
