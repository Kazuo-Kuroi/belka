#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-16
# SPDX-License-Identifier: MIT
#
# Ukiyo-e (contrib/ukiyoe), built without its CMake files:
#
#   - ukfontc and ukunigen, for the build host (UK_HOST); the fonts they
#     compile (UK_FONTS) and the Unicode tables, which do not depend on
#     the toolchain;
#   - the libraries, static: the common code, the client library, the
#     widgets, the server's core and the desktop's parts;
#   - the server (ukiyoe), the C programs (ukiyoe-hello, ukiyoe-demo,
#     ukiyoe-files, ukiyoe-open, ukiyoe-term) and ukdm, the display
#     manager.
#
# The C++ binding (lk.hpp, lkw.hpp) is headers. The gallery, its C++
# example, is built by GCC's g++ once the cross compiler is there (make
# cross-compiler), against the shared C++ runtime the images then have.
# The KMS and SDL backends (Linux) are not built; the Belka backend takes
# their place.
#

UK              := contrib/ukiyoe
UK_OBJ          := $(SYS_OBJ)/ukiyoe
UK_GEN          := $(SYS_OBJ)/ukiyoe/gen
UK_INC          := $(SYS_OBJ)/ukiyoe/include
UK_HOST         := build/host-ukiyoe
UK_FONTS        := build/ukiyoe-fonts
UK_SHARE        := /usr/share/ukiyoe

UK_UI_SIZES     := 11 13 16 20
UK_UI_PX        := 13
UK_UNIFONT      := $(UK)/third_party/unifont
UK_UNIFONT_V    := 18.0.02
UK_UNICODE_V    := 18.0.0

# Belka's own headers Ukiyo-e includes as a system's: libdisplay's, and
# the evdev records'.
UK_INC_HDRS     := $(UK_INC)/display.h $(UK_INC)/sys/input.h \
                   $(UK_INC)/sys/input-event-codes.h
$(UK_INC)/display.h: usr/lib/libdisplay/display.h
	@mkdir -p $(dir $@)
	cp $< $@
$(UK_INC)/sys/%.h: sys/sys/%.h
	@mkdir -p $(dir $@)
	cp $< $@

UK_CFLAGS       := $(OWN_CFLAGS) -std=c11 -D__belka__ \
                   -I$(UK_INC) -I$(UK)/include -I$(UK)/src/common \
                   -I$(UK)/src/server -I$(UK)/src/desktop \
                   -DUKIYOE_INSTALLED_FONT_DIR='"$(UK_SHARE)/fonts"' \
                   -DUKIYOE_BUILD_FONT_DIR='"$(UK_SHARE)/fonts"' \
                   -DUKIYOE_INSTALLED_CHESTRC='"$(UK_SHARE)/chestrc"' \
                   -DUKIYOE_INSTALLED_FILETYPES='"$(UK_SHARE)/filetypes"' \
                   -DUKIYOE_INSTALLED_TERMRC='"$(UK_SHARE)/termrc"' \
                   -DUKIYOE_UI_PX=$(UK_UI_PX) \
                   -DUKIYOE_UI_SIZES=$(subst $(eval) ,$(comma),$(UK_UI_SIZES)) \
                   -DUKIYOE_HAVE_SDL=0 -DUKIYOE_HAVE_KMS=0 -DUKIYOE_HAVE_BELKA=1
comma           := ,

UK_HDRS         := $(wildcard $(UK)/include/ukiyoe/*.h $(UK)/src/*/*.h) \
                   $(UK_INC_HDRS) $(MLIBC)

# --- The build host's tools, and what they make. ---

$(UK_HOST)/%: $(UK)/tools/%.c
	@mkdir -p $(dir $@)
	$(HOSTCC) -std=c11 -O2 -o $@ $<

$(UK_GEN)/uk_unidata.c: $(UK_HOST)/ukunigen $(UK)/third_party/unicode/UnicodeData.txt
	@mkdir -p $(dir $@)
	$(UK_HOST)/ukunigen $(UK)/third_party/unicode/UnicodeData.txt \
	    $(UK_UNICODE_V) $@

# tools/embed.cmake's output: the file's bytes and a NUL, and their count.
define UK_EMBED
	@mkdir -p $(dir $@)
	{ printf '/* Generated from %s. Do not edit. */\n' $<; \
	  printf '#include <stddef.h>\nextern const char %s[];\n' $(1); \
	  printf 'extern const size_t %s_len;\nconst char %s[] = {\n' $(1) $(1); \
	  od -An -v -tx1 $< | awk '{ s = "   "; \
	      for (i = 1; i <= NF; i++) s = s " 0x" $$i ","; print s }'; \
	  printf '    0\n};\nconst size_t %s_len = %d;\n' $(1) \
	      $$(wc -c < $<); } > $@.tmp
	mv $@.tmp $@
endef
$(UK_GEN)/chestrc_default.c: $(UK)/data/chestrc
	$(call UK_EMBED,uk_chest_default_text)
$(UK_GEN)/filetypes_default.c: $(UK)/data/filetypes
	$(call UK_EMBED,ukd_filetypes_default_text)

# The fonts: Unifont (and its upper planes), Noto Sans's strikes, and
# Noto Sans CJK's, unpacked from their archive.
UK_STRIKES      := $(foreach px,$(UK_UI_SIZES),$(foreach s,regular bold,$(s)-$(px)))
UK_FONT_FILES   := $(UK_FONTS)/unifont.ukf $(UK_FONTS)/unifont-upper.ukf \
                   $(patsubst %,$(UK_FONTS)/notosans-%.ukf,$(UK_STRIKES)) \
                   $(patsubst %,$(UK_FONTS)/notosanscjk-%.ukf,$(UK_STRIKES))

$(UK_FONTS)/unifont.ukf: $(UK_HOST)/ukfontc \
                $(UK_UNIFONT)/unifont-$(UK_UNIFONT_V).bdf \
                $(UK_UNIFONT)/unifont-combining-$(UK_UNIFONT_V).txt
	@mkdir -p $(dir $@)
	$(UK_HOST)/ukfontc -o $@ \
	    -c $(UK_UNIFONT)/unifont-combining-$(UK_UNIFONT_V).txt \
	    $(UK_UNIFONT)/unifont-$(UK_UNIFONT_V).bdf
$(UK_FONTS)/unifont-upper.ukf: $(UK_HOST)/ukfontc \
                $(UK_UNIFONT)/unifont_upper-$(UK_UNIFONT_V).hex \
                $(UK_UNIFONT)/unifont-combining-$(UK_UNIFONT_V).txt
	@mkdir -p $(dir $@)
	$(UK_HOST)/ukfontc -o $@ \
	    -c $(UK_UNIFONT)/unifont-combining-$(UK_UNIFONT_V).txt \
	    $(UK_UNIFONT)/unifont_upper-$(UK_UNIFONT_V).hex
$(UK_FONTS)/notosans-%.ukf: $(UK_HOST)/ukfontc $(UK)/fonts/notosans-%.bdf \
                $(UK)/fonts/notosans-%.kern
	@mkdir -p $(dir $@)
	$(UK_HOST)/ukfontc -o $@ -k $(UK)/fonts/notosans-$*.kern \
	    $(UK)/fonts/notosans-$*.bdf
$(UK_FONTS)/cjk.stamp: $(UK)/fonts/notosanscjk-strikes.tar.xz
	@mkdir -p $(UK_FONTS)/cjk
	xz -dc $< | tar -xf - -C $(UK_FONTS)/cjk
	touch $@
$(UK_FONTS)/notosanscjk-%.ukf: $(UK_HOST)/ukfontc $(UK_FONTS)/cjk.stamp
	$(UK_HOST)/ukfontc -o $@ -k $(UK_FONTS)/cjk/notosanscjk-$*.kern \
	    $(UK_FONTS)/cjk/notosanscjk-$*.bdf

# --- The libraries. ---

UK_COMMON_SRCS  := $(addprefix $(UK)/src/common/,uk_utf8.c uk_font.c \
                   uk_text.c uk_conn.c uk_spawn.c uk_transport_unix.c)
UK_CLIENT_SRCS  := $(addprefix $(UK)/src/client/,lk_builder.c lk_display.c)
UK_WIDGET_SRCS  := $(addprefix $(UK)/src/widgets/,lkw_widget.c lkw_app.c \
                   lkw_layout.c lkw_basic.c lkw_text.c lkw_scroll.c \
                   lkw_views.c lkw_utf8.c lkw_editor.c lkw_dialog.c)
UK_SERVER_SRCS  := $(addprefix $(UK)/src/server/,uk_dl_validate.c \
                   uk_raster.c uk_textdraw.c uk_decor.c uk_shell.c \
                   uk_menu.c uk_tooltip.c uk_im_passthrough.c uk_dialog.c \
                   uk_cursor.c uk_server.c uk_chestrc.c \
                   uk_backend_headless.c uk_backend_sdl_none.c \
                   uk_backend_kms_none.c uk_backend_belka.c uk_hid.c \
                   uk_keymap_builtin.c)
UK_DESKTOP_SRCS := $(addprefix $(UK)/src/desktop/,ukd_fileops.c \
                   ukd_filetypes.c ukd_icons.c)
# The terminal's core. Belka's ptys are posix_openpt's, with no STREAMS
# modules to push and no openpty in the build's headers' sense.
UK_TERM_SRCS    := $(addprefix $(UK)/src/term/,ukt_pty_unix.c \
                   ukt_screen.c ukt_config.c)

UK_OBJS_OF      = $(patsubst $(UK)/%.c,$(UK_OBJ)/%.o,$(1))

$(UK_OBJ)/%.o: $(UK)/%.c $(UK_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(UK_CFLAGS) -c -o $@ $<
$(UK_OBJ)/gen/%.o: $(UK_GEN)/%.c $(UK_HDRS)
	@mkdir -p $(dir $@)
	$(LIBC_CC) $(UK_CFLAGS) -c -o $@ $<

UK_COMMON_LIB   := $(UK_OBJ)/libukiyoe_common.a
UK_CLIENT_LIB   := $(UK_OBJ)/libukiyoe.a
UK_WIDGET_LIB   := $(UK_OBJ)/libukiyoe-widgets.a
UK_SERVER_LIB   := $(UK_OBJ)/libukiyoe_server_core.a
UK_DESKTOP_LIB  := $(UK_OBJ)/libukiyoe_desktop.a
UK_TERM_LIB     := $(UK_OBJ)/libukiyoe_term.a

$(call UK_OBJS_OF,$(UK_TERM_SRCS) $(UK)/src/term/ukiyoe_term.c): \
                UK_CFLAGS += -I$(UK)/src/term -DUKT_HAVE_POSIX_OPENPT=1 \
                -DUKT_HAVE_GRANTPT=1 -DUKT_HAVE_STROPTS=0 -DUKT_HAVE_OPENPTY=0

$(UK_COMMON_LIB): $(call UK_OBJS_OF,$(UK_COMMON_SRCS)) $(UK_OBJ)/gen/uk_unidata.o
$(UK_CLIENT_LIB): $(call UK_OBJS_OF,$(UK_CLIENT_SRCS))
$(UK_WIDGET_LIB): $(call UK_OBJS_OF,$(UK_WIDGET_SRCS))
$(UK_SERVER_LIB): $(call UK_OBJS_OF,$(UK_SERVER_SRCS)) \
                $(UK_OBJ)/gen/chestrc_default.o
$(UK_DESKTOP_LIB): $(call UK_OBJS_OF,$(UK_DESKTOP_SRCS)) \
                $(UK_OBJ)/gen/filetypes_default.o
$(UK_TERM_LIB): $(call UK_OBJS_OF,$(UK_TERM_SRCS))
$(UK_COMMON_LIB) $(UK_CLIENT_LIB) $(UK_WIDGET_LIB) $(UK_SERVER_LIB) \
$(UK_DESKTOP_LIB) $(UK_TERM_LIB):
	rm -f $@
	ar rcs $@ $^

# --- The programs. ---

UK_PROGS        := $(addprefix $(SYS_DIR)/,ukiyoe ukiyoe-hello ukiyoe-demo \
                   ukiyoe-files ukiyoe-open ukiyoe-term)

$(SYS_DIR)/ukiyoe: $(UK_OBJ)/src/server/main.o $(UK_SERVER_LIB) \
                $(UK_COMMON_LIB) $(DSP_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(UK_OBJ)/src/server/main.o $(UK_SERVER_LIB) \
	    $(UK_COMMON_LIB) $(DSP_LIB))
$(SYS_DIR)/ukiyoe-hello: $(UK_OBJ)/examples/hello.o $(UK_CLIENT_LIB) \
                $(UK_COMMON_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(UK_OBJ)/examples/hello.o $(UK_CLIENT_LIB) \
	    $(UK_COMMON_LIB))
$(SYS_DIR)/ukiyoe-demo: $(UK_OBJ)/examples/demo.o $(UK_WIDGET_LIB) \
                $(UK_CLIENT_LIB) $(UK_COMMON_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(UK_OBJ)/examples/demo.o $(UK_WIDGET_LIB) \
	    $(UK_CLIENT_LIB) $(UK_COMMON_LIB))
$(SYS_DIR)/ukiyoe-files: $(UK_OBJ)/src/desktop/ukiyoe_files.o \
                $(UK_DESKTOP_LIB) $(UK_WIDGET_LIB) $(UK_CLIENT_LIB) \
                $(UK_COMMON_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(UK_OBJ)/src/desktop/ukiyoe_files.o \
	    $(UK_DESKTOP_LIB) $(UK_WIDGET_LIB) $(UK_CLIENT_LIB) \
	    $(UK_COMMON_LIB))
$(SYS_DIR)/ukiyoe-open: $(UK_OBJ)/src/desktop/ukiyoe_open.o \
                $(UK_DESKTOP_LIB) $(UK_COMMON_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(UK_OBJ)/src/desktop/ukiyoe_open.o \
	    $(UK_DESKTOP_LIB) $(UK_COMMON_LIB))

$(SYS_DIR)/ukiyoe-term: $(UK_OBJ)/src/term/ukiyoe_term.o $(UK_TERM_LIB) \
                $(UK_WIDGET_LIB) $(UK_CLIENT_LIB) $(UK_COMMON_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(UK_OBJ)/src/term/ukiyoe_term.o $(UK_TERM_LIB) \
	    $(UK_WIDGET_LIB) $(UK_CLIENT_LIB) $(UK_COMMON_LIB))

# The gallery: every widget, through the C++ binding.
UK_CXX          := build/toolchain-cross/bin/x86_64-unknown-belka-g++
# The installed runtime, which no rule makes: an image build must not
# start the compiler's (make cross-compiler does that).
UK_CXX_STAMP    := build/toolchain-cross/x86_64-unknown-belka/lib/$\
                   libstdc++.so.6
ifneq ($(wildcard $(UK_CXX_STAMP)),)
UK_PROGS        += $(SYS_DIR)/ukiyoe-gallery
$(SYS_DIR)/ukiyoe-gallery: $(UK)/examples/gallery.cpp \
                $(UK)/include/ukiyoe/lk.hpp $(UK)/include/ukiyoe/lkw.hpp \
                $(UK_WIDGET_LIB) $(UK_CLIENT_LIB) $(UK_COMMON_LIB) \
                $(UK_CXX_STAMP)
	$(UK_CXX) -std=c++11 -O2 -Wall -I$(UK)/include -o $@ $< \
	    $(UK_WIDGET_LIB) $(UK_CLIENT_LIB) $(UK_COMMON_LIB)
endif

# ukdm, the display manager (src/dm), its Belka parts: its greeter's
# text is misc-fixed 8x13, its passwords checked against /etc/shadow
# with the compat library's crypt, and what a session left open on the
# input devices revoked.
UKDM_OBJS       := $(call UK_OBJS_OF,$(addprefix $(UK)/src/dm/,ukdm.c \
                   ukdm_belka.c ukdm_auth_shadow.c ukdm_greet.c \
                   ukdm_input.c ukdm_devices.c))
$(UKDM_OBJS): UK_CFLAGS += -I$(UK)/src/dm -I$(UK)/third_party/misc-fixed \
                -DUKDM_HAVE_REVOKE=1
$(UKDM_OBJS): $(UK)/third_party/misc-fixed/ascii8x13.h
$(SYS_DIR)/ukdm: $(UKDM_OBJS) $(DSP_LIB) $(SYS_DEPS)
	$(call SYS_LINK,$(UKDM_OBJS) $(DSP_LIB))

ukiyoe: $(UK_PROGS) $(SYS_DIR)/ukdm $(UK_FONT_FILES)
.PHONY: ukiyoe

# On every root image (tools/mkroot.sh).
UK_IMAGE_DEPS   := $(UK_PROGS) $(SYS_DIR)/ukdm $(UK_FONT_FILES) \
                   $(wildcard $(UK)/data/* $(UK)/docs/* $(UK)/man/* \
                   $(UK)/third_party/*/OFL*.txt \
                   $(UK)/third_party/noto-cjk/LICENSE $(UK)/README* $(UK)/CHANGES \
                   $(UK)/LICENSE)
$(ROOT_IMG) $(ROOT_LIVE_IMG) test-boot: $(UK_IMAGE_DEPS)
