cmake_minimum_required(VERSION 3.16)
project(ukiyoe VERSION 0.1.2 LANGUAGES C CXX)

option(UKIYOE_BUILD_TESTS "Build tests" ON)
option(UKIYOE_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(UKIYOE_WERROR "Treat warnings as errors" OFF)
set(UKIYOE_SDL "AUTO" CACHE STRING "Build the SDL2 nested backend: AUTO, ON or OFF")
set(UKIYOE_BELKA "AUTO" CACHE STRING "Build the Belka backend (libdisplay): AUTO, ON or OFF")
set(UKIYOE_UKDM "AUTO" CACHE STRING "Build ukdm, the display manager on Belka and Linux: AUTO, ON or OFF")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wstrict-overflow=2)
  if(UKIYOE_WERROR)
    add_compile_options(-Werror)
  endif()
  if(UKIYOE_SANITIZE)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer
                        -fno-sanitize-recover=all)
    add_link_options(-fsanitize=address,undefined)
  endif()
endif()

# Shared by client and server.
include(GNUInstallDirs)
include(CheckSymbolExists)

# IPC transport. Unix domain sockets everywhere by default; a STREAMS
# implementation of src/common/uk_transport.h can be selected where it
# makes sense once written.
set(UKIYOE_TRANSPORT "unix" CACHE STRING "IPC transport: unix or streams")
set_property(CACHE UKIYOE_TRANSPORT PROPERTY STRINGS unix streams)
if(NOT UKIYOE_TRANSPORT STREQUAL "unix")
  message(FATAL_ERROR "UKIYOE_TRANSPORT=${UKIYOE_TRANSPORT} is not implemented yet")
endif()

set(UKIYOE_UNIFONT_VERSION 18.0.02)
set(UKIYOE_UNICODE_VERSION 18.0.0)
set(UNIFONT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unifont)
set(UNICODE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicode)

# ---- Build-time tools --------------------------------------------------------
# These run on the build machine. (Cross-compiling will need them built for
# the host; not handled yet.)

add_executable(ukunigen tools/ukunigen.c)
add_executable(ukfontc tools/ukfontc.c)

set(UNIDATA_C ${CMAKE_CURRENT_BINARY_DIR}/generated/uk_unidata.c)
add_custom_command(
  OUTPUT ${UNIDATA_C}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/generated
  COMMAND ukunigen ${UNICODE_DIR}/UnicodeData.txt ${UKIYOE_UNICODE_VERSION} ${UNIDATA_C}
  DEPENDS ukunigen ${UNICODE_DIR}/UnicodeData.txt
  COMMENT "Generating Unicode tables (UCD ${UKIYOE_UNICODE_VERSION})"
  VERBATIM)

set(UKIYOE_FONT_DIR ${CMAKE_CURRENT_BINARY_DIR}/fonts)
set(UNIFONT_UKF ${UKIYOE_FONT_DIR}/unifont.ukf)
add_custom_command(
  OUTPUT ${UNIFONT_UKF}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${UKIYOE_FONT_DIR}
  COMMAND ukfontc -o ${UNIFONT_UKF}
          -c ${UNIFONT_DIR}/unifont-combining-${UKIYOE_UNIFONT_VERSION}.txt
          ${UNIFONT_DIR}/unifont-${UKIYOE_UNIFONT_VERSION}.bdf
  DEPENDS ukfontc
          ${UNIFONT_DIR}/unifont-${UKIYOE_UNIFONT_VERSION}.bdf
          ${UNIFONT_DIR}/unifont-combining-${UKIYOE_UNIFONT_VERSION}.txt
  COMMENT "Compiling GNU Unifont ${UKIYOE_UNIFONT_VERSION}"
  VERBATIM)

# Unifont's upper planes (historic scripts, symbols, CJK extensions...):
# the last fallback. GNU ships them as .hex only.
set(UNIFONT_UPPER_UKF ${UKIYOE_FONT_DIR}/unifont-upper.ukf)
add_custom_command(
  OUTPUT ${UNIFONT_UPPER_UKF}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${UKIYOE_FONT_DIR}
  COMMAND ukfontc -o ${UNIFONT_UPPER_UKF}
          -c ${UNIFONT_DIR}/unifont-combining-${UKIYOE_UNIFONT_VERSION}.txt
          ${UNIFONT_DIR}/unifont_upper-${UKIYOE_UNIFONT_VERSION}.hex
  DEPENDS ukfontc
          ${UNIFONT_DIR}/unifont_upper-${UKIYOE_UNIFONT_VERSION}.hex
          ${UNIFONT_DIR}/unifont-combining-${UKIYOE_UNIFONT_VERSION}.txt
  COMMENT "Compiling GNU Unifont ${UKIYOE_UNIFONT_VERSION}, upper planes"
  VERBATIM)

# The UI face: Noto Sans strikes prerendered by tools/ukttfc and kept in
# fonts/ (BDF plus kerning), so building needs no FreeType. One strike per
# size and style; UKIYOE_UI_PX is the default size the server announces.
set(UKIYOE_UI_SIZES 11 13 16 20)
set(UKIYOE_UI_PX 13)
set(NOTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/noto)
set(STRIKE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/fonts)
set(UI_FONTS)
foreach(px ${UKIYOE_UI_SIZES})
  foreach(style regular bold)
    set(name notosans-${style}-${px})
    set(ukf ${UKIYOE_FONT_DIR}/${name}.ukf)
    add_custom_command(
      OUTPUT ${ukf}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${UKIYOE_FONT_DIR}
      COMMAND ukfontc -o ${ukf} -k ${STRIKE_DIR}/${name}.kern
              ${STRIKE_DIR}/${name}.bdf
      DEPENDS ukfontc ${STRIKE_DIR}/${name}.bdf ${STRIKE_DIR}/${name}.kern
      COMMENT "Compiling Noto Sans ${style} ${px} px"
      VERBATIM)
    list(APPEND UI_FONTS ${ukf})
  endforeach()
endforeach()
# The CJK face: Noto Sans CJK JP strikes at the same sizes, kept as one
# archive of BDF plus kerning (fonts/notosanscjk-strikes.tar.xz, about
# 6 MB; the BDF alone would be 54 MB), unpacked into the build tree.
set(CJK_ARCHIVE ${STRIKE_DIR}/notosanscjk-strikes.tar.xz)
set(CJK_SRC_DIR ${CMAKE_CURRENT_BINARY_DIR}/cjk-strikes)
set(CJK_SOURCES)
foreach(px ${UKIYOE_UI_SIZES})
  foreach(style regular bold)
    list(APPEND CJK_SOURCES ${CJK_SRC_DIR}/notosanscjk-${style}-${px}.bdf
                            ${CJK_SRC_DIR}/notosanscjk-${style}-${px}.kern)
  endforeach()
endforeach()
add_custom_command(
  OUTPUT ${CJK_SOURCES}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${CJK_SRC_DIR}
  COMMAND ${CMAKE_COMMAND} -E chdir ${CJK_SRC_DIR}
          ${CMAKE_COMMAND} -E tar xf ${CJK_ARCHIVE}
  COMMAND ${CMAKE_COMMAND} -E touch ${CJK_SOURCES}
  DEPENDS ${CJK_ARCHIVE}
  COMMENT "Unpacking the Noto Sans CJK strikes"
  VERBATIM)
foreach(px ${UKIYOE_UI_SIZES})
  foreach(style regular bold)
    set(name notosanscjk-${style}-${px})
    set(ukf ${UKIYOE_FONT_DIR}/${name}.ukf)
    add_custom_command(
      OUTPUT ${ukf}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${UKIYOE_FONT_DIR}
      COMMAND ukfontc -o ${ukf} -k ${CJK_SRC_DIR}/${name}.kern
              ${CJK_SRC_DIR}/${name}.bdf
      DEPENDS ukfontc ${CJK_SRC_DIR}/${name}.bdf ${CJK_SRC_DIR}/${name}.kern
      COMMENT "Compiling Noto Sans CJK ${style} ${px} px"
      VERBATIM)
    list(APPEND UI_FONTS ${ukf})
  endforeach()
endforeach()

set(UI_UKF ${UKIYOE_FONT_DIR}/notosans-regular-${UKIYOE_UI_PX}.ukf)
set(UI_BOLD_UKF ${UKIYOE_FONT_DIR}/notosans-bold-${UKIYOE_UI_PX}.ukf)
add_custom_target(ukiyoe_fonts ALL DEPENDS ${UNIFONT_UKF} ${UNIFONT_UPPER_UKF}
                  ${UI_FONTS})

# Regenerating the strikes from the outline fonts needs FreeType, and only
# then: `cmake --build build --target ukiyoe_regenerate_strikes`.
find_package(Freetype QUIET)
if(FREETYPE_FOUND)
  add_executable(ukttfc tools/ukttfc.c)
  target_link_libraries(ukttfc PRIVATE Freetype::Freetype)
  set(regen)
  foreach(px ${UKIYOE_UI_SIZES})
    foreach(style regular bold)
      if(style STREQUAL "regular")
        set(ttf ${NOTO_DIR}/NotoSans-Regular.ttf)
      else()
        set(ttf ${NOTO_DIR}/NotoSans-Bold.ttf)
      endif()
      set(name notosans-${style}-${px})
      list(APPEND regen COMMAND ukttfc -s ${px}
           -o ${STRIKE_DIR}/${name}.bdf -k ${STRIKE_DIR}/${name}.kern ${ttf})
    endforeach()
  endforeach()
  add_custom_target(ukiyoe_regenerate_strikes ${regen} DEPENDS ukttfc
    COMMENT "Prerendering Noto Sans into fonts/" VERBATIM)

  # The CJK strikes: download the pinned outline fonts (about 33 MB, not
  # kept in the repository), prerender every size and weight with Noto
  # Sans's line metrics at that size, and pack them reproducibly.
  set(cjk_otf ${CMAKE_CURRENT_BINARY_DIR}/noto-cjk)
  set(cjk_stage ${CMAKE_CURRENT_BINARY_DIR}/cjk-regen)
  set(regen COMMAND ${CMAKE_COMMAND} -DDEST=${cjk_otf}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch_noto_cjk.cmake
            COMMAND ${CMAKE_COMMAND} -E rm -rf ${cjk_stage}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${cjk_stage})
  set(members)
  foreach(px ${UKIYOE_UI_SIZES})
    # Ascent and descent of the Noto Sans strike at this size.
    file(STRINGS ${STRIKE_DIR}/notosans-regular-${px}.bdf asc
         REGEX "^FONT_ASCENT " LIMIT_COUNT 1)
    file(STRINGS ${STRIKE_DIR}/notosans-regular-${px}.bdf desc
         REGEX "^FONT_DESCENT " LIMIT_COUNT 1)
    string(REGEX REPLACE "^FONT_ASCENT " "" asc "${asc}")
    string(REGEX REPLACE "^FONT_DESCENT " "" desc "${desc}")
    foreach(style regular bold)
      if(style STREQUAL "regular")
        set(otf ${cjk_otf}/NotoSansCJKjp-Regular.otf)
      else()
        set(otf ${cjk_otf}/NotoSansCJKjp-Bold.otf)
      endif()
      set(name notosanscjk-${style}-${px})
      list(APPEND regen COMMAND ukttfc -s ${px} -a ${asc} -d ${desc}
           -o ${cjk_stage}/${name}.bdf -k ${cjk_stage}/${name}.kern ${otf})
      list(APPEND members ${name}.bdf ${name}.kern)
    endforeach()
  endforeach()
  list(APPEND regen COMMAND ${CMAKE_COMMAND} -E chdir ${cjk_stage}
       ${CMAKE_COMMAND} -E tar cJf ${CJK_ARCHIVE}
       "--mtime=1970-01-01 00:00:00 UTC" ${members})
  add_custom_target(ukiyoe_regenerate_cjk_strikes ${regen} DEPENDS ukttfc
    COMMENT "Prerendering Noto Sans CJK into fonts/notosanscjk-strikes.tar.xz"
    VERBATIM)
endif()

# ---- Libraries ---------------------------------------------------------------

# Shared by client and server: UTF-8, fonts, text layout, Unicode tables,
# message framing and the transport.
add_library(ukiyoe_common STATIC
  src/common/uk_utf8.c
  src/common/uk_font.c
  src/common/uk_text.c
  src/common/uk_conn.c
  src/common/uk_spawn.c
  src/common/uk_transport_${UKIYOE_TRANSPORT}.c
  ${UNIDATA_C})
target_include_directories(ukiyoe_common PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src/common)

# libukiyoe: the client library applications link.
add_library(ukiyoe
  src/client/lk_builder.c
  src/client/lk_display.c)
target_include_directories(ukiyoe PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(ukiyoe PRIVATE ukiyoe_common)
set_target_properties(ukiyoe PROPERTIES
  VERSION ${PROJECT_VERSION} SOVERSION 0)

# libukiyoe-widgets: the widget library (lkw_), on libukiyoe's public API.
add_library(ukiyoe_widgets
  src/widgets/lkw_widget.c
  src/widgets/lkw_app.c
  src/widgets/lkw_layout.c
  src/widgets/lkw_basic.c
  src/widgets/lkw_text.c
  src/widgets/lkw_scroll.c
  src/widgets/lkw_views.c
  src/widgets/lkw_utf8.c
  src/widgets/lkw_editor.c
  src/widgets/lkw_dialog.c)
set_target_properties(ukiyoe_widgets PROPERTIES OUTPUT_NAME ukiyoe-widgets
  VERSION ${PROJECT_VERSION} SOVERSION 0)
target_link_libraries(ukiyoe_widgets PUBLIC ukiyoe)
install(TARGETS ukiyoe_widgets LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)

# The default chestrc, built into the server (and installed as a copy).
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/chestrc_default.c
  COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/data/chestrc
          -DOUT=${CMAKE_CURRENT_BINARY_DIR}/chestrc_default.c
          -DNAME=uk_chest_default_text
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed.cmake
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/data/chestrc
          ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed.cmake
  VERBATIM)

# Server core: everything but main(). Linked into the server executable
# and the tests.
add_library(ukiyoe_server_core STATIC
  src/server/uk_dl_validate.c
  src/server/uk_raster.c
  src/server/uk_textdraw.c
  src/server/uk_decor.c
  src/server/uk_shell.c
  src/server/uk_menu.c
  src/server/uk_tooltip.c
  src/server/uk_im_passthrough.c
  src/server/uk_dialog.c
  src/server/uk_cursor.c
  src/server/uk_server.c
  src/server/uk_chestrc.c
  ${CMAKE_CURRENT_BINARY_DIR}/chestrc_default.c
  src/server/uk_backend_headless.c)
target_include_directories(ukiyoe_server_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/server)
target_link_libraries(ukiyoe_server_core PUBLIC ukiyoe_common)

# The desktop's shared parts: file types and icons, for ukiyoe-open and
# the file manager. Not installed.
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/filetypes_default.c
  COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/data/filetypes
          -DOUT=${CMAKE_CURRENT_BINARY_DIR}/filetypes_default.c
          -DNAME=ukd_filetypes_default_text
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed.cmake
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/data/filetypes
          ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed.cmake
  VERBATIM)
add_library(ukiyoe_desktop STATIC
  src/desktop/ukd_fileops.c
  src/desktop/ukd_filetypes.c
  src/desktop/ukd_icons.c
  ${CMAKE_CURRENT_BINARY_DIR}/filetypes_default.c)
target_include_directories(ukiyoe_desktop PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/desktop)
target_link_libraries(ukiyoe_desktop PUBLIC ukiyoe_common)

# The terminal's core: ptys, the screen and termrc. How this system opens
# a pty is found here; src/term/ukt_pty.h says what another platform's
# implementation must provide (UKIYOE_PTY_SOURCE names it).
include(CheckSymbolExists)
include(CheckIncludeFile)
set(UKIYOE_PTY_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/term/ukt_pty_unix.c"
    CACHE FILEPATH "The ukt_pty.h implementation for this platform")
set(PTY_DEFS)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
elseif(CMAKE_SYSTEM_NAME STREQUAL "SunOS")
  set(CMAKE_REQUIRED_DEFINITIONS -D__EXTENSIONS__)
elseif(APPLE)
  set(CMAKE_REQUIRED_DEFINITIONS -D_DARWIN_C_SOURCE)
endif()
check_symbol_exists(posix_openpt "stdlib.h;fcntl.h" UKT_HAVE_POSIX_OPENPT)
check_symbol_exists(grantpt "stdlib.h" UKT_HAVE_GRANTPT_)
check_symbol_exists(ptsname "stdlib.h" UKT_HAVE_PTSNAME)
check_include_file(stropts.h UKT_HAVE_STROPTS)
set(PTY_LIBS)
set(UKT_OPENPTY_HEADER "")
foreach(h pty.h util.h libutil.h)
  if(NOT UKT_OPENPTY_HEADER)
    check_include_file(${h} HAVE_${h})
    string(MAKE_C_IDENTIFIER "UKT_OPENPTY_IN_${h}" var)
    if(HAVE_${h})
      check_symbol_exists(openpty "sys/types.h;${h}" ${var})
      if(NOT ${var})
        set(CMAKE_REQUIRED_LIBRARIES util)
        check_symbol_exists(openpty "sys/types.h;${h}" ${var}_UTIL)
        unset(CMAKE_REQUIRED_LIBRARIES)
        if(${var}_UTIL)
          set(${var} 1)
          set(PTY_LIBS util)
        endif()
      endif()
      if(${var})
        set(UKT_OPENPTY_HEADER "<${h}>")
      endif()
    endif()
  endif()
endforeach()
unset(CMAKE_REQUIRED_DEFINITIONS)
foreach(v UKT_HAVE_POSIX_OPENPT UKT_HAVE_STROPTS)
  if(${v})
    list(APPEND PTY_DEFS ${v}=1)
  else()
    list(APPEND PTY_DEFS ${v}=0)
  endif()
endforeach()
if(UKT_HAVE_GRANTPT_ AND UKT_HAVE_PTSNAME)
  list(APPEND PTY_DEFS UKT_HAVE_GRANTPT=1)
else()
  list(APPEND PTY_DEFS UKT_HAVE_GRANTPT=0)
endif()
if(UKT_OPENPTY_HEADER)
  list(APPEND PTY_DEFS UKT_HAVE_OPENPTY=1 "UKT_OPENPTY_HEADER=${UKT_OPENPTY_HEADER}")
else()
  list(APPEND PTY_DEFS UKT_HAVE_OPENPTY=0)
endif()
message(STATUS "Ukiyo-e: pty methods: ${PTY_DEFS}")
add_library(ukiyoe_term STATIC
  ${UKIYOE_PTY_SOURCE}
  src/term/ukt_screen.c
  src/term/ukt_config.c)
target_include_directories(ukiyoe_term PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src/term)
target_compile_definitions(ukiyoe_term PRIVATE ${PTY_DEFS})
target_link_libraries(ukiyoe_term PUBLIC ukiyoe_common ${PTY_LIBS})

# Nested backend through SDL2 (development only).
set(UKIYOE_HAVE_SDL 0)
if(NOT UKIYOE_SDL STREQUAL "OFF")
  find_package(SDL2 CONFIG QUIET)
  if(SDL2_FOUND)
    set(UKIYOE_HAVE_SDL 1)
  elseif(UKIYOE_SDL STREQUAL "ON")
    message(FATAL_ERROR "UKIYOE_SDL=ON but SDL2 was not found")
  endif()
endif()
if(UKIYOE_HAVE_SDL)
  target_sources(ukiyoe_server_core PRIVATE src/server/uk_backend_sdl.c)
  if(TARGET SDL2::SDL2)
    target_link_libraries(ukiyoe_server_core PUBLIC SDL2::SDL2)
  else()
    target_link_libraries(ukiyoe_server_core PUBLIC SDL2::SDL2-static)
  endif()
  message(STATUS "Ukiyo-e: SDL2 nested backend enabled (${SDL2_VERSION})")
else()
  target_sources(ukiyoe_server_core PRIVATE src/server/uk_backend_sdl_none.c)
  message(STATUS "Ukiyo-e: SDL2 nested backend disabled (UKIYOE_SDL=${UKIYOE_SDL})")
endif()

# Keyboard layouts (xkbcommon) and the evdev key table, for backends that
# read raw keys (KMS). Linux only for now.
set(UKIYOE_HAVE_XKB 0)
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  pkg_check_modules(XKBCOMMON QUIET IMPORTED_TARGET xkbcommon)
  if(XKBCOMMON_FOUND)
    set(UKIYOE_HAVE_XKB 1)
    target_sources(ukiyoe_server_core PRIVATE
      src/server/uk_hid.c
      src/server/uk_keymap.c)
    target_link_libraries(ukiyoe_server_core PUBLIC PkgConfig::XKBCOMMON)
    message(STATUS "Ukiyo-e: xkbcommon keymaps enabled (${XKBCOMMON_VERSION})")
  endif()
endif()

# Linux console backend: KMS/DRM, libinput, libudev, xkbcommon; logind
# through libsystemd when present (else devices are opened directly).
set(UKIYOE_KMS "AUTO" CACHE STRING "Build the KMS backend: AUTO, ON or OFF")
set(UKIYOE_HAVE_KMS 0)
if(NOT UKIYOE_KMS STREQUAL "OFF" AND UKIYOE_HAVE_XKB)
  pkg_check_modules(KMSDEPS QUIET IMPORTED_TARGET libdrm libinput>=1.19 libudev)
  if(KMSDEPS_FOUND)
    set(UKIYOE_HAVE_KMS 1)
    target_sources(ukiyoe_server_core PRIVATE
      src/server/uk_backend_kms.c
      src/server/uk_session.c)
    target_link_libraries(ukiyoe_server_core PUBLIC PkgConfig::KMSDEPS)
    pkg_check_modules(SYSTEMD QUIET IMPORTED_TARGET libsystemd)
    if(SYSTEMD_FOUND)
      target_link_libraries(ukiyoe_server_core PUBLIC PkgConfig::SYSTEMD)
      set_source_files_properties(src/server/uk_session.c PROPERTIES
        COMPILE_DEFINITIONS UKIYOE_HAVE_LOGIND=1)
    endif()
    message(STATUS "Ukiyo-e: KMS backend enabled (logind: ${SYSTEMD_FOUND})")
  endif()
endif()
if(NOT UKIYOE_HAVE_KMS)
  if(UKIYOE_KMS STREQUAL "ON")
    message(FATAL_ERROR "UKIYOE_KMS=ON but libdrm, libinput (1.19 or later), libudev or xkbcommon were not found")
  endif()
  target_sources(ukiyoe_server_core PRIVATE src/server/uk_backend_kms_none.c)
endif()

# Belka backend: its display driver through libdisplay, evdev input from
# <sys/input.h>, and the built-in US keymap where xkbcommon is not found.
set(UKIYOE_HAVE_BELKA 0)
if(NOT UKIYOE_BELKA STREQUAL "OFF")
  find_path(BELKA_DISPLAY_INCLUDE display.h)
  find_path(BELKA_EVDEV_INCLUDE sys/input.h)
  find_library(BELKA_DISPLAY_LIB display)
  if(BELKA_DISPLAY_INCLUDE AND BELKA_EVDEV_INCLUDE AND BELKA_DISPLAY_LIB)
    set(CMAKE_REQUIRED_INCLUDES ${BELKA_DISPLAY_INCLUDE})
    check_symbol_exists(DSP_FD_ENV display.h UKIYOE_BELKA_LIBDISPLAY)
    unset(CMAKE_REQUIRED_INCLUDES)
    if(UKIYOE_BELKA_LIBDISPLAY)
      set(UKIYOE_HAVE_BELKA 1)
    endif()
  endif()
endif()
if(UKIYOE_HAVE_BELKA)
  target_sources(ukiyoe_server_core PRIVATE src/server/uk_backend_belka.c)
  if(NOT UKIYOE_HAVE_XKB)
    target_sources(ukiyoe_server_core PRIVATE
      src/server/uk_hid.c
      src/server/uk_keymap_builtin.c)
  endif()
  target_include_directories(ukiyoe_server_core PRIVATE
    ${BELKA_DISPLAY_INCLUDE} ${BELKA_EVDEV_INCLUDE})
  target_link_libraries(ukiyoe_server_core PUBLIC ${BELKA_DISPLAY_LIB})
  message(STATUS "Ukiyo-e: Belka backend enabled (keymap: ${UKIYOE_HAVE_XKB})")
else()
  if(UKIYOE_BELKA STREQUAL "ON")
    message(FATAL_ERROR "UKIYOE_BELKA=ON but Belka's libdisplay (display.h with DSP_FD_ENV) or <sys/input.h> was not found")
  endif()
  target_sources(ukiyoe_server_core PRIVATE src/server/uk_backend_belka_none.c)
endif()

# The server.
add_executable(ukiyoe_server src/server/main.c)
string(REPLACE ";" "," UI_SIZES_C "${UKIYOE_UI_SIZES}")
set_target_properties(ukiyoe_server PROPERTIES OUTPUT_NAME ukiyoe)
target_link_libraries(ukiyoe_server PRIVATE ukiyoe_server_core)
target_compile_definitions(ukiyoe_server PRIVATE
  UKIYOE_INSTALLED_FONT_DIR="${CMAKE_INSTALL_FULL_DATADIR}/ukiyoe/fonts"
  UKIYOE_BUILD_FONT_DIR="${UKIYOE_FONT_DIR}"
  UKIYOE_INSTALLED_CHESTRC="${CMAKE_INSTALL_FULL_DATADIR}/ukiyoe/chestrc"
  UKIYOE_UI_PX=${UKIYOE_UI_PX}
  UKIYOE_UI_SIZES=${UI_SIZES_C}
  UKIYOE_HAVE_SDL=${UKIYOE_HAVE_SDL}
  UKIYOE_HAVE_KMS=${UKIYOE_HAVE_KMS}
  UKIYOE_HAVE_BELKA=${UKIYOE_HAVE_BELKA})
add_dependencies(ukiyoe_server ukiyoe_fonts)

# Example client.
add_executable(ukiyoe_hello examples/hello.c)
set_target_properties(ukiyoe_hello PROPERTIES OUTPUT_NAME ukiyoe-hello)
target_link_libraries(ukiyoe_hello PRIVATE ukiyoe)
add_executable(ukiyoe_demo examples/demo.c)
set_target_properties(ukiyoe_demo PROPERTIES OUTPUT_NAME ukiyoe-demo)
target_link_libraries(ukiyoe_demo PRIVATE ukiyoe_widgets)
add_executable(ukiyoe_gallery examples/gallery.cpp)
set_target_properties(ukiyoe_gallery PROPERTIES OUTPUT_NAME ukiyoe-gallery)
target_link_libraries(ukiyoe_gallery PRIVATE ukiyoe_widgets)

add_executable(ukiyoe_open src/desktop/ukiyoe_open.c)
set_target_properties(ukiyoe_open PROPERTIES OUTPUT_NAME ukiyoe-open)
target_link_libraries(ukiyoe_open PRIVATE ukiyoe_desktop)
target_compile_definitions(ukiyoe_open PRIVATE
  UKIYOE_INSTALLED_FILETYPES="${CMAKE_INSTALL_FULL_DATADIR}/ukiyoe/filetypes")

add_executable(ukiyoe_files src/desktop/ukiyoe_files.c)
set_target_properties(ukiyoe_files PROPERTIES OUTPUT_NAME ukiyoe-files)
target_link_libraries(ukiyoe_files PRIVATE ukiyoe_desktop ukiyoe_widgets)
target_compile_definitions(ukiyoe_files PRIVATE
  UKIYOE_INSTALLED_FILETYPES="${CMAKE_INSTALL_FULL_DATADIR}/ukiyoe/filetypes")

add_executable(ukiyoe_term_app src/term/ukiyoe_term.c)
set_target_properties(ukiyoe_term_app PROPERTIES OUTPUT_NAME ukiyoe-term)
target_link_libraries(ukiyoe_term_app PRIVATE ukiyoe_term ukiyoe_widgets)
target_compile_definitions(ukiyoe_term_app PRIVATE
  UKIYOE_INSTALLED_TERMRC="${CMAKE_INSTALL_FULL_DATADIR}/ukiyoe/termrc")

# ukdm, the display manager: on Belka, over its libdisplay; on Linux,
# over KMS (libdrm) on a VT, with PAM when it is found.
set(UKIYOE_UKDM_PAM "AUTO" CACHE STRING "ukdm on Linux: check logins with PAM: AUTO, ON or OFF")
set(UKIYOE_HAVE_UKDM 0)
set(UKDM_PLATFORM "")
if(NOT UKIYOE_UKDM STREQUAL "OFF")
  find_path(UKDM_DISPLAY_INCLUDE display.h)
  find_path(UKDM_EVDEV_INCLUDE sys/input.h)
  find_library(UKDM_DISPLAY_LIB display)
  find_library(UKDM_CRYPT_LIB NAMES crypt compat)
  if(UKDM_DISPLAY_INCLUDE AND UKDM_EVDEV_INCLUDE AND UKDM_DISPLAY_LIB
     AND UKDM_CRYPT_LIB)
    set(CMAKE_REQUIRED_INCLUDES ${UKDM_DISPLAY_INCLUDE})
    check_symbol_exists(DSP_FD_ENV display.h UKIYOE_HAVE_LIBDISPLAY)
    unset(CMAKE_REQUIRED_INCLUDES)
    if(UKIYOE_HAVE_LIBDISPLAY)
      set(UKDM_PLATFORM belka)
    endif()
  endif()
  if(NOT UKDM_PLATFORM AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(PkgConfig_FOUND)
      pkg_check_modules(UKDM_DRM QUIET IMPORTED_TARGET libdrm)
    endif()
    check_include_file(linux/vt.h UKDM_HAVE_LINUX_VT)
    check_include_file(linux/input.h UKDM_HAVE_LINUX_INPUT)
    check_include_file(crypt.h UKDM_HAVE_CRYPT_H)
    if(UKDM_DRM_FOUND AND UKDM_HAVE_LINUX_VT AND UKDM_HAVE_LINUX_INPUT
       AND UKDM_CRYPT_LIB)
      set(UKDM_PLATFORM linux)
    endif()
  endif()
  if(UKDM_PLATFORM)
    set(UKIYOE_HAVE_UKDM 1)
  elseif(UKIYOE_UKDM STREQUAL "ON")
    message(FATAL_ERROR "UKIYOE_UKDM=ON but neither Belka's libdisplay nor, on Linux, libdrm, <linux/vt.h>, <linux/input.h> and crypt were found")
  endif()
endif()
set(UKDM_PAM 0)
if(UKDM_PLATFORM STREQUAL "linux" AND NOT UKIYOE_UKDM_PAM STREQUAL "OFF")
  find_path(UKDM_PAM_INCLUDE security/pam_appl.h)
  find_library(UKDM_PAM_LIB pam)
  if(UKDM_PAM_INCLUDE AND UKDM_PAM_LIB)
    set(UKDM_PAM 1)
  elseif(UKIYOE_UKDM_PAM STREQUAL "ON")
    message(FATAL_ERROR "UKIYOE_UKDM_PAM=ON but <security/pam_appl.h> or libpam were not found")
  endif()
endif()
# The parts every platform shares, as a library the tests link too.
if(UKIYOE_HAVE_UKDM)
  add_library(ukdm_core STATIC src/dm/ukdm_greet.c src/dm/ukdm_input.c
    src/dm/ukdm_devices.c)
  # revoke(2), to close what a session left open on the devices; on
  # Belka only, where ukdm hands them over (glibc's is a stub).
  if(UKDM_PLATFORM STREQUAL "belka")
    set(CMAKE_REQUIRED_DEFINITIONS -D_DEFAULT_SOURCE)
    check_symbol_exists(revoke unistd.h UKDM_HAVE_REVOKE)
    unset(CMAKE_REQUIRED_DEFINITIONS)
  endif()
  if(UKDM_HAVE_REVOKE)
    target_compile_definitions(ukdm_core PRIVATE UKDM_HAVE_REVOKE=1)
  endif()
  target_include_directories(ukdm_core PUBLIC src/dm
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/misc-fixed)
  if(UKDM_PLATFORM STREQUAL "belka")
    target_include_directories(ukdm_core PUBLIC
      ${UKDM_DISPLAY_INCLUDE} ${UKDM_EVDEV_INCLUDE})
    add_executable(ukdm src/dm/ukdm.c src/dm/ukdm_belka.c
      src/dm/ukdm_auth_shadow.c)
    target_link_libraries(ukdm PRIVATE ukdm_core ${UKDM_DISPLAY_LIB}
      ${UKDM_CRYPT_LIB})
  else()
    target_include_directories(ukdm_core PUBLIC src/dm/linux)
    if(UKDM_PAM)
      set(UKDM_AUTH src/dm/ukdm_auth_pam.c)
    else()
      set(UKDM_AUTH src/dm/ukdm_auth_shadow.c)
    endif()
    add_executable(ukdm src/dm/ukdm.c src/dm/ukdm_linux.c src/dm/ukdm_kms.c
      ${UKDM_AUTH})
    target_link_libraries(ukdm PRIVATE ukdm_core PkgConfig::UKDM_DRM)
    if(UKDM_PAM)
      target_include_directories(ukdm PRIVATE ${UKDM_PAM_INCLUDE})
      target_link_libraries(ukdm PRIVATE ${UKDM_PAM_LIB})
      install(FILES data/ukdm.pam DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/pam.d
              RENAME ukdm)
    else()
      target_link_libraries(ukdm PRIVATE ${UKDM_CRYPT_LIB})
      if(UKDM_HAVE_CRYPT_H)
        target_compile_definitions(ukdm PRIVATE UKDM_HAVE_CRYPT_H=1)
      endif()
    endif()
  endif()
  target_compile_definitions(ukdm PRIVATE
    UKDM_CONFIG="${CMAKE_INSTALL_FULL_SYSCONFDIR}/ukdm.conf"
    UKDM_PIDFILE="${CMAKE_INSTALL_FULL_LOCALSTATEDIR}/run/ukdm.pid")
  install(TARGETS ukdm RUNTIME DESTINATION ${CMAKE_INSTALL_SBINDIR})
  install(FILES data/ukdm.conf DESTINATION ${CMAKE_INSTALL_SYSCONFDIR})
  install(FILES man/ukdm.8 DESTINATION ${CMAKE_INSTALL_MANDIR}/man8)
  message(STATUS "Ukiyo-e: ukdm for ${UKDM_PLATFORM} (PAM: ${UKDM_PAM})")
endif()

install(TARGETS ukiyoe_server ukiyoe_hello ukiyoe_demo ukiyoe_gallery
                ukiyoe_open ukiyoe_files ukiyoe_term_app
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS ukiyoe LIBRARY DESTINATION lib ARCHIVE DESTINATION lib)
install(DIRECTORY include/ukiyoe DESTINATION include)
install(FILES data/chestrc data/filetypes data/termrc
        DESTINATION ${CMAKE_INSTALL_DATADIR}/ukiyoe)
install(FILES README.md CHANGES LICENSE DESTINATION ${CMAKE_INSTALL_DOCDIR})
# Manual pages; ukiyoe-gallery(1) and ukiyoe-hello(1) are ukiyoe-demo(1).
file(GLOB UKIYOE_MAN1 ${CMAKE_CURRENT_SOURCE_DIR}/man/*.1)
file(GLOB UKIYOE_MAN3 ${CMAKE_CURRENT_SOURCE_DIR}/man/*.3)
file(GLOB UKIYOE_MAN5 ${CMAKE_CURRENT_SOURCE_DIR}/man/*.5)
foreach(alias ukiyoe-gallery ukiyoe-hello)
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/man/${alias}.1 ".so man1/ukiyoe-demo.1\n")
  list(APPEND UKIYOE_MAN1 ${CMAKE_CURRENT_BINARY_DIR}/man/${alias}.1)
endforeach()
install(FILES ${UKIYOE_MAN1} DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
install(FILES ${UKIYOE_MAN3} DESTINATION ${CMAKE_INSTALL_MANDIR}/man3)
install(FILES ${UKIYOE_MAN5} DESTINATION ${CMAKE_INSTALL_MANDIR}/man5)
# A release tarball carries the HTML documentation, built by
# tools/release.sh; a git checkout does not.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/docs/html/index.html)
  install(DIRECTORY docs/html/ DESTINATION ${CMAKE_INSTALL_DOCDIR}/html)
endif()
# The compiled fonts are modified versions of Unifont, Noto Sans and Noto
# Sans CJK under the OFL; ship the licenses.
install(FILES ${UNIFONT_UKF} ${UNIFONT_UPPER_UKF} ${UI_FONTS}
              ${UNIFONT_DIR}/OFL-1.1.txt
        DESTINATION share/ukiyoe/fonts)
install(FILES ${NOTO_DIR}/OFL.txt DESTINATION share/ukiyoe/fonts
        RENAME NotoSans-OFL.txt)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/noto-cjk/LICENSE
        DESTINATION share/ukiyoe/fonts RENAME NotoSansCJK-OFL.txt)

if(UKIYOE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
