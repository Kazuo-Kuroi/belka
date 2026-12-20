#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# zsh 5.9 (contrib/zsh), built without its configure script and its
# generator scripts: the configuration is usr/lib/compat/zsh/config.h,
# and Belka's own tools write what zsh's build would generate:
#
#   tools/zsh-makepro.awk   each source file's .pro and .epro prototypes;
#   tools/zsh-modules.awk   the modules' .mdh headers, bltinmods.list and
#                           zshxmods.h, from the .mdd descriptions;
#   tools/zsh-signames.sh   signames.c and the zsh/system module's
#                           errnames.c, from mlibc's headers;
#   tools/zsh-widgets.awk   zle's thingy and widget tables.
#
# Every module is linked into the one program (zsh has no DYNAMIC here).
# Generated files live flat in $(ZSH_GEN), with empty Zle, Modules and
# Builtins directories beside them and config.h one level up, so that
# the sources' "../config.h" and "../../config.h" find it through the
# include path as they do in zsh's own tree.
#

ZSH             := contrib/zsh/Src
ZSH_PORT        := usr/lib/compat/zsh
ZSH_OBJ         := $(SYS_OBJ)/zsh
ZSH_GEN         := $(ZSH_OBJ)/gen/Src
ZSH_VERSION     := 5.9

# Module descriptions, in the order the shell registers them.
ZSH_MDDS        := $(ZSH)/zsh.mdd \
                   $(addprefix $(ZSH)/Builtins/,rlimits.mdd sched.mdd) \
                   $(addprefix $(ZSH)/Modules/,clone.mdd datetime.mdd \
                   files.mdd langinfo.mdd mapfile.mdd mathfunc.mdd \
                   nearcolor.mdd newuser.mdd param_private.mdd \
                   parameter.mdd regex.mdd socket.mdd stat.mdd system.mdd \
                   tcp.mdd termcap.mdd terminfo.mdd watch.mdd zftp.mdd \
                   zprof.mdd zpty.mdd zselect.mdd zutil.mdd) \
                   $(addprefix $(ZSH)/Zle/,compctl.mdd complete.mdd \
                   complist.mdd computil.mdd deltochar.mdd zle.mdd \
                   zleparameter.mdd)

ZSH_MAIN_SRCS   := builtin compat cond context exec glob hashtable \
                   hashnameddir hist init input jobs lex linklist loop math \
                   mem module options params parse pattern prompt signals \
                   sort string subst text utils openssh_bsd_setres_id main
ZSH_MOD_SRCS    := $(addprefix Builtins/,rlimits sched) \
                   $(addprefix Modules/,clone datetime files langinfo \
                   mapfile mathfunc nearcolor newuser param_private \
                   parameter regex socket stat system tcp termcap terminfo \
                   watch zftp zprof zpty zselect zutil) \
                   $(addprefix Zle/,compctl complete compcore compmatch \
                   compresult complist computil deltochar zle_bindings \
                   zle_hist zle_keymap zle_main zle_misc zle_move \
                   zle_params zle_refresh zle_thingy zle_tricky zle_utils \
                   zle_vi zle_word textobjects zleparameter)
ZSH_SRCS        := $(ZSH_MAIN_SRCS) $(ZSH_MOD_SRCS)

# Generated sources: compiled like the others, from $(ZSH_GEN).
ZSH_GEN_SRCS    := signames errnames

ZSH_OBJS        := $(addprefix $(ZSH_OBJ)/,$(addsuffix .o,$(notdir $(ZSH_SRCS)) \
                   $(ZSH_GEN_SRCS)))
ZSH_PROS        := $(addprefix $(ZSH_GEN)/,$(addsuffix .epro,$(notdir $(ZSH_SRCS)) \
                   $(ZSH_GEN_SRCS)))
ZSH_MDHS        := $(addprefix $(ZSH_GEN)/,$(addsuffix .mdh,$(basename \
                   $(notdir $(ZSH_MDDS)))))
ZSH_HDRS        := $(ZSH_GEN)/../config.h $(ZSH_GEN)/zshpaths.h \
                   $(ZSH_GEN)/zshterm.h $(ZSH_GEN)/zshcurses.h \
                   $(ZSH_GEN)/version.h $(ZSH_GEN)/patchlevel.h \
                   $(ZSH_GEN)/sigcount.h $(ZSH_GEN)/errcount.h \
                   $(ZSH_GEN)/bltinmods.list $(ZSH_GEN)/zshxmods.h \
                   $(addprefix $(ZSH_GEN)/,thingies.list widgets.list \
                   zle_things.h zle_widget.h)
ZSH_SRC_HDRS    := $(wildcard $(ZSH)/*.h $(ZSH)/*/*.h) $(ZSH_PORT)/config.h

ZSH_CFLAGS      := $(IMPORT_CFLAGS) -DHAVE_CONFIG_H \
                   -I$(ZSH_GEN) -I$(ZSH_GEN)/Zle -I$(ZSH_GEN)/Modules \
                   -I$(ZSH_GEN)/Builtins -I$(ZSH) -I$(ZSH)/Zle \
                   -I$(ZSH)/Modules -I$(ZSH)/Builtins -I$(TI) \
                   -Wno-unused-variable -Wno-unused-but-set-variable \
                   -Wno-unused-function -Wno-char-subscripts \
                   -Wno-parentheses -Wno-pointer-sign

# zsh's directories for functions and scripts, flat as configure lays
# them out by default.
ZSH_SHARE       := /usr/share/zsh

$(ZSH_GEN)/../config.h: $(ZSH_PORT)/config.h
	@mkdir -p $(ZSH_GEN)/Zle $(ZSH_GEN)/Modules $(ZSH_GEN)/Builtins
	cp $< $@

$(ZSH_GEN)/zshpaths.h:
	@mkdir -p $(dir $@)
	{ echo '#define MODULE_DIR "/usr/lib/zsh/$(ZSH_VERSION)"'; \
	  echo '#define SITESCRIPT_DIR "$(ZSH_SHARE)/scripts"'; \
	  echo '#define SCRIPT_DIR "$(ZSH_SHARE)/$(ZSH_VERSION)/scripts"'; \
	  echo '#define SITEFPATH_DIR "$(ZSH_SHARE)/site-functions"'; \
	  echo '#define FPATH_DIR "$(ZSH_SHARE)/$(ZSH_VERSION)/functions"'; \
	} > $@.tmp && mv $@.tmp $@

$(ZSH_GEN)/zshterm.h:
	@mkdir -p $(dir $@)
	echo '#include <term.h>' > $@

$(ZSH_GEN)/zshcurses.h:
	@mkdir -p $(dir $@)
	: > $@

$(ZSH_GEN)/version.h:
	@mkdir -p $(dir $@)
	echo '#define ZSH_VERSION "$(ZSH_VERSION)"' > $@

$(ZSH_GEN)/patchlevel.h: $(ZSH)/patchlevel.h.release
	@mkdir -p $(dir $@)
	cp $< $@

$(ZSH_GEN)/signames.c: tools/zsh-signames.sh $(MLIBC)
	@mkdir -p $(dir $@)
	sh tools/zsh-signames.sh "$(LIBC_CC) $(IMPORT_CFLAGS)" sig > $@.tmp && \
	    mv $@.tmp $@

$(ZSH_GEN)/errnames.c: tools/zsh-signames.sh $(MLIBC)
	@mkdir -p $(dir $@)
	sh tools/zsh-signames.sh "$(LIBC_CC) $(IMPORT_CFLAGS)" err > $@.tmp && \
	    mv $@.tmp $@

$(ZSH_GEN)/sigcount.h: $(ZSH_GEN)/signames.c
	grep 'define.*SIGCOUNT' $< > $@.tmp && mv $@.tmp $@

$(ZSH_GEN)/errcount.h: $(ZSH_GEN)/errnames.c
	grep 'define.*ERRCOUNT' $< > $@.tmp && mv $@.tmp $@

$(ZSH_GEN)/bltinmods.list $(ZSH_GEN)/zshxmods.h $(ZSH_MDHS) &: \
                $(ZSH_MDDS) tools/zsh-modules.awk
	@mkdir -p $(ZSH_GEN)
	LC_ALL=C awk -v out=$(ZSH_GEN) -f tools/zsh-modules.awk $(ZSH_MDDS)

$(ZSH_GEN)/thingies.list: $(ZSH)/Zle/iwidgets.list tools/zsh-widgets.awk
	@mkdir -p $(dir $@)
	LC_ALL=C awk -v what=thingies -f tools/zsh-widgets.awk $< > $@.tmp && mv $@.tmp $@
$(ZSH_GEN)/widgets.list: $(ZSH)/Zle/iwidgets.list tools/zsh-widgets.awk
	@mkdir -p $(dir $@)
	LC_ALL=C awk -v what=widgets -f tools/zsh-widgets.awk $< > $@.tmp && mv $@.tmp $@
$(ZSH_GEN)/zle_things.h: $(ZSH)/Zle/iwidgets.list tools/zsh-widgets.awk
	@mkdir -p $(dir $@)
	LC_ALL=C awk -v what=things -f tools/zsh-widgets.awk $< > $@.tmp && mv $@.tmp $@
$(ZSH_GEN)/zle_widget.h: $(ZSH)/Zle/iwidgets.list tools/zsh-widgets.awk
	@mkdir -p $(dir $@)
	LC_ALL=C awk -v what=widget -f tools/zsh-widgets.awk $< > $@.tmp && mv $@.tmp $@

# Prototypes, one rule per source directory; the guard names the file
# as zsh's makepro.awk does (Src_Zle_complist).
define ZSH_PRO_RULE
$(ZSH_GEN)/%.epro $(ZSH_GEN)/%.pro &: $(1)/%.c tools/zsh-makepro.awk
	@mkdir -p $(ZSH_GEN)
	LC_ALL=C awk -v guard=$(2)_$$* -v epro=$(ZSH_GEN)/$$*.epro.tmp \
	    -v pro=$(ZSH_GEN)/$$*.pro.tmp -f tools/zsh-makepro.awk $$< && \
	    mv $(ZSH_GEN)/$$*.epro.tmp $(ZSH_GEN)/$$*.epro && \
	    mv $(ZSH_GEN)/$$*.pro.tmp $(ZSH_GEN)/$$*.pro
endef
$(eval $(call ZSH_PRO_RULE,$(ZSH),Src))
$(eval $(call ZSH_PRO_RULE,$(ZSH)/Builtins,Src_Builtins))
$(eval $(call ZSH_PRO_RULE,$(ZSH)/Modules,Src_Modules))
$(eval $(call ZSH_PRO_RULE,$(ZSH)/Zle,Src_Zle))
$(eval $(call ZSH_PRO_RULE,$(ZSH_GEN),Src))

# Every object waits for every generated header: the .mdh files reach
# across modules, and the set is small.
ZSH_ALL_GEN     := $(ZSH_HDRS) $(ZSH_PROS) $(ZSH_MDHS)

define ZSH_OBJ_RULE
$(ZSH_OBJ)/%.o: $(1)/%.c $(ZSH_ALL_GEN) $(ZSH_SRC_HDRS) $(MLIBC) $(COMPAT_HDRS)
	@mkdir -p $(ZSH_OBJ)
	$(LIBC_CC) $(ZSH_CFLAGS) -c -o $$@ $$<
endef
$(eval $(call ZSH_OBJ_RULE,$(ZSH)))
$(eval $(call ZSH_OBJ_RULE,$(ZSH)/Builtins))
$(eval $(call ZSH_OBJ_RULE,$(ZSH)/Modules))
$(eval $(call ZSH_OBJ_RULE,$(ZSH)/Zle))
$(eval $(call ZSH_OBJ_RULE,$(ZSH_GEN)))

$(SYS_DIR)/zsh: $(ZSH_OBJS) $(TI_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(ZSH_OBJS) $(TI_LIB))

zsh: $(SYS_DIR)/zsh
.PHONY: zsh
