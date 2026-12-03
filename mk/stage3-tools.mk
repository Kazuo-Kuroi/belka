# Issue 6 terminal, encoding and development utilities.
STAGE3_NAMES := tabs mesg write newgrp uuencode uudecode ctags
STAGE3_TOOLS := $(addprefix $(SYS_DIR)/,$(STAGE3_NAMES))
STAGE3_BSD   := contrib/freebsd/usr.bin
STAGE3_DOCS  := $(foreach prog,tabs mesg ctags,$(STAGE3_BSD)/$(prog)/$(prog).1) \
                $(STAGE3_BSD)/bintrans/uuencode.format.5 $(STAGE3_BSD)/NOTICE.stage3 \
                $(foreach prog,newgrp write uuencode,usr/bin/$(prog)/$(prog).1)
BINTRANS     := $(STAGE3_BSD)/bintrans
CTAGS_OBJS   := $(addprefix $(SYS_OBJ)/$(STAGE3_BSD)/ctags/,\
                    C.o ctags.o fortran.o lisp.o print.o tree.o yacc.o)

$(SYS_OBJ)/$(STAGE3_BSD)/tabs/tabs.o: COMPAT_XFLAGS := -I$(TI) -I$(TI_OBJ)
$(SYS_OBJ)/$(STAGE3_BSD)/tabs/tabs.o: $(TI_HDRS)
$(CTAGS_OBJS): $(STAGE3_BSD)/ctags/ctags.h
$(addprefix $(SYS_OBJ)/$(BINTRANS)/,base64.o uuencode.o uudecode.o): $(BINTRANS)/base64.h

$(SYS_DIR)/tabs: $(SYS_OBJ)/$(STAGE3_BSD)/tabs/tabs.o $(TI_LIB) $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$< $(TI_LIB))

$(SYS_DIR)/mesg: $(SYS_OBJ)/$(STAGE3_BSD)/mesg/mesg.o $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$<)

$(SYS_DIR)/ctags: $(CTAGS_OBJS) $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$(CTAGS_OBJS))

$(SYS_DIR)/uuencode $(SYS_DIR)/uudecode: $(SYS_DIR)/%: \
    $(SYS_OBJ)/$(BINTRANS)/%.o $(SYS_OBJ)/$(BINTRANS)/base64.o $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$(filter $(SYS_OBJ)/$(BINTRANS)/%.o,$^))

$(SYS_OBJ)/stage3/%.o:
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(OWN_CFLAGS) -c -o $@ $<

$(SYS_OBJ)/stage3/write.o: usr/bin/write/write.c $(MLIBC)
$(SYS_OBJ)/stage3/newgrp.o: usr/bin/newgrp/newgrp.c $(MLIBC)

$(SYS_DIR)/write: $(SYS_OBJ)/stage3/write.o $(SYS_DYNDEPS)
	$(call SYS_DYNLINK,$<)

$(SYS_DIR)/newgrp: $(SYS_OBJ)/stage3/newgrp.o $(SYS_DEPS)
	$(call SYS_LINK,$<)
