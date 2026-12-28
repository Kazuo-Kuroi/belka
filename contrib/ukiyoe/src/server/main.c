/* SPDX-License-Identifier: MIT */
/*
 * ukiyoe - the Ukiyo-e server.
 *
 *   ukiyoe [--backend belka|kms|sdl|headless] [--scale N] [--display NAME]
 *          [--size WxH] [--font PATH]... [--focus click|pointer]
 *          [--kb-layout L] [--kb-variant V] [--kb-options O]
 *          [--exec COMMAND]... [--chestrc PATH] [--no-toolchest]
 *          [--dump FILE] [--quiet]
 *   ukiyoe --check-chestrc PATH
 *
 * The default backend is belka where it is built (Belka's display
 * driver); else sdl (nested in a window) when a host display is
 * available, kms (the console) otherwise if built, else headless. With
 * belka or kms, the desktop takes the display's own mode and --size is
 * ignored; Ctrl+Alt+Backspace quits. --dump writes the last rendered
 * desktop as a PPM image on exit. Each --exec COMMAND is run through
 * /bin/sh -c once the server listens, as the shell starts programs (in
 * their own session, in the home folder, with UKIYOE_DISPLAY set): a
 * session's first programs. The toolchest's menus come from --chestrc
 * PATH, else $XDG_CONFIG_HOME/ukiyoe/chestrc, else the installed
 * default.
 * --check-chestrc reports a chestrc's errors and warnings and exits: 0 if
 * the server would load it.
 *
 * When started by a path (./build/ukiyoe), the server puts its own
 * folder first on PATH, for itself and the programs it starts, so the
 * toolchest and the file manager find the Ukiyo-e programs built beside
 * it before any installed ones.
 */
#if defined(__linux__) || defined(__belka__)
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../common/uk_transport.h"
#include "uk_backend.h"
#include "uk_keymap.h"
#include "uk_server.h"

static uk_server *g_server;

static void on_signal(int sig)
{
    (void)sig;
    if (g_server)
        uk_server_stop(g_server);
}

static int dump_ppm(const char *path, const uk_surface *s)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    fprintf(f, "P6\n%d %d\n255\n", (int)s->width, (int)s->height);
    for (int32_t y = 0; y < s->height; y++)
        for (int32_t x = 0; x < s->width; x++) {
            uint32_t p = s->px[(size_t)y * (size_t)s->stride + (size_t)x];
            unsigned char rgb[3] = { (unsigned char)(p >> 16),
                                     (unsigned char)(p >> 8),
                                     (unsigned char)p };
            fwrite(rgb, 1, 3, f);
        }
    return fclose(f);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: ukiyoe [--backend belka|kms|sdl|headless] [--scale N] [--display NAME]\n"
            "              [--size WxH] [--ui-size PX]\n"
            "              [[--font-size PX] [--font PATH]... [--bold-font PATH]...]...\n"
            "              [--mono-font PATH]...\n"
            "              [--focus click|pointer]\n"
            "              [--kb-layout L] [--kb-variant V] [--kb-options O]\n"
            "              [--exec COMMAND]... [--chestrc PATH] [--no-toolchest]\n"
            "              [--dump FILE] [--quiet] [--probe]\n"
            "       ukiyoe --check-chestrc PATH\n");
}

static void chest_print(void *ud, const char *source, uint32_t line,
                        bool error, const char *msg)
{
    (void)ud;
    if (line)
        fprintf(stderr, "%s:%u: %s: %s\n", source, line,
                error ? "error" : "warning", msg);
    else
        fprintf(stderr, "%s: %s: %s\n", source, error ? "error" : "warning",
                msg);
}

static int check_chestrc(const char *path)
{
    uk_chest *c = uk_chest_parse_file(path, chest_print, NULL);
    if (!c) {
        if (errno == ENOENT)
            fprintf(stderr, "%s: error: no such file\n", path);
        return 1;
    }
    printf("%s: %u menus, %u items\n", path, uk_chest_menu_count(c),
           uk_chest_item_count(c));
    uk_chest_free(c);
    return 0;
}

/* Put the folder of argv0 (if it names one) first on PATH. */
static void own_folder_first(const char *argv0)
{
    const char *slash = argv0 ? strrchr(argv0, '/') : NULL;
    if (!slash)
        return; /* found on PATH already */
    char dir[4096];
    size_t n = (size_t)(slash - argv0);
    if (argv0[0] != '/') {
        if (!getcwd(dir, sizeof dir))
            return;
        size_t c = strlen(dir);
        if (c + 1 + n + 1 > sizeof dir)
            return;
        dir[c] = '/';
        memcpy(dir + c + 1, argv0, n);
        dir[c + 1 + n] = '\0';
    } else {
        if (n + 1 > sizeof dir)
            return;
        memcpy(dir, argv0, n ? n : 1);
        dir[n ? n : 1] = '\0';
    }
    const char *path = getenv("PATH");
    size_t len = strlen(dir) + 1 + (path ? strlen(path) : 0) + 1;
    char *np = malloc(len);
    if (!np)
        return;
    snprintf(np, len, "%s%s%s", dir, path && *path ? ":" : "",
             path ? path : "");
    setenv("PATH", np, 1);
    free(np);
}

int main(int argc, char **argv)
{
    own_folder_first(argc > 0 ? argv[0] : NULL);
    const char *display = NULL, *dump = NULL, *backend = NULL;
    int width = 1280, height = 1024, scale = 1;
    uk_server_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.show_clock = true;
    cfg.show_toolchest = true;
    uk_keymap_config kb;
    memset(&kb, 0, sizeof kb);
    static const char *exec[32];
    cfg.exec_commands = exec;
    cfg.chestrc_system = UKIYOE_INSTALLED_CHESTRC;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--display") && v) {
            display = v;
            i++;
        } else if (!strcmp(a, "--size") && v) {
            if (sscanf(v, "%dx%d", &width, &height) != 2) {
                usage();
                return 2;
            }
            i++;
        } else if (!strcmp(a, "--ui-size") && v) {
            cfg.default_px = (uint32_t)atoi(v);
            if (cfg.default_px == 0 || cfg.default_px > UK_FONT_PX_MAX) {
                usage();
                return 2;
            }
            i++;
        } else if (!strcmp(a, "--font-size") && v) {
            /* Starts a size: the --font and --bold-font after it are its
             * chains. */
            int px = atoi(v);
            if (px <= 0 || px > UK_FONT_PX_MAX ||
                cfg.size_count >= UK_FONT_SIZES_MAX || cfg.font_count) {
                usage();
                return 2;
            }
            cfg.sizes[cfg.size_count++].px = (uint32_t)px;
            i++;
        } else if (!strcmp(a, "--font") && v) {
            uk_font_size_config *z =
                cfg.size_count ? &cfg.sizes[cfg.size_count - 1] : NULL;
            if (z && z->font_count < UK_FONTSET_MAX)
                z->font_paths[z->font_count++] = v;
            else if (!z && cfg.font_count < UK_FONTSET_MAX)
                cfg.font_paths[cfg.font_count++] = v;
            i++;
        } else if (!strcmp(a, "--bold-font") && v) {
            uk_font_size_config *z =
                cfg.size_count ? &cfg.sizes[cfg.size_count - 1] : NULL;
            if (z && z->bold_font_count < UK_FONTSET_MAX)
                z->bold_font_paths[z->bold_font_count++] = v;
            else if (!z && cfg.bold_font_count < UK_FONTSET_MAX)
                cfg.bold_font_paths[cfg.bold_font_count++] = v;
            i++;
        } else if (!strcmp(a, "--mono-font") && v) {
            if (cfg.mono_font_count < UK_FONTSET_MAX)
                cfg.mono_font_paths[cfg.mono_font_count++] = v;
            i++;
        } else if (!strcmp(a, "--focus") && v) {
            if (!strcmp(v, "pointer"))
                cfg.focus_follows_pointer = true;
            else if (strcmp(v, "click")) {
                usage();
                return 2;
            }
            i++;
        } else if (!strcmp(a, "--kb-layout") && v) {
            kb.layout = v;
            i++;
        } else if (!strcmp(a, "--kb-variant") && v) {
            kb.variant = v;
            i++;
        } else if (!strcmp(a, "--kb-options") && v) {
            kb.options = v;
            i++;
        } else if (!strcmp(a, "--backend") && v) {
            backend = v;
            i++;
        } else if (!strcmp(a, "--scale") && v) {
            scale = atoi(v);
            i++;
        } else if (!strcmp(a, "--exec") && v) {
            if (cfg.exec_count >= sizeof exec / sizeof exec[0]) {
                usage();
                return 2;
            }
            exec[cfg.exec_count++] = v;
            i++;
        } else if (!strcmp(a, "--chestrc") && v) {
            cfg.chestrc_path = v;
            i++;
        } else if (!strcmp(a, "--no-toolchest")) {
            cfg.show_toolchest = false;
        } else if (!strcmp(a, "--check-chestrc") && v) {
            return check_chestrc(v);
        } else if (!strcmp(a, "--dump") && v) {
            dump = v;
            i++;
        } else if (!strcmp(a, "--probe")) {
            /* What the kms backend would see; changes nothing. */
            return uk_kms_probe(stdout) > 0 ? 0 : 1;
        } else if (!strcmp(a, "--quiet")) {
            cfg.quiet = true;
        } else {
            usage();
            return 2;
        }
    }

    /* Default fonts, at every size built: Noto Sans, then Noto Sans CJK,
     * then Unifont for everything else (its upper planes last); the bold face is bold Noto Sans
     * and bold Noto Sans CJK (then the regular chain). The installed
     * copies, else the ones in the build tree. */
    static const int ui_sizes[] = { UKIYOE_UI_SIZES };
    enum { NSIZES = sizeof ui_sizes / sizeof ui_sizes[0] };
    static char def_ui[NSIZES][512], def_bold[NSIZES][512], def_uni[512];
    static char def_upper[512];
    static char def_cjk[NSIZES][512], def_cjk_bold[NSIZES][512];
    const char *dir = UKIYOE_INSTALLED_FONT_DIR;
    snprintf(def_uni, sizeof def_uni, "%s/unifont.ukf", dir);
    if (access(def_uni, R_OK) != 0)
        dir = UKIYOE_BUILD_FONT_DIR;
    snprintf(def_uni, sizeof def_uni, "%s/unifont.ukf", dir);
    snprintf(def_upper, sizeof def_upper, "%s/unifont-upper.ukf", dir);
    /* The monospace faces are Unifont, whatever the other fonts. */
    if (cfg.mono_font_count == 0 && access(def_uni, R_OK) == 0) {
        cfg.mono_font_paths[cfg.mono_font_count++] = def_uni;
        if (access(def_upper, R_OK) == 0)
            cfg.mono_font_paths[cfg.mono_font_count++] = def_upper;
    }
    if (cfg.size_count == 0 && cfg.font_count == 0) {
        for (int i = 0; i < NSIZES && i < UK_FONT_SIZES_MAX; i++) {
            snprintf(def_ui[i], sizeof def_ui[i], "%s/notosans-regular-%d.ukf",
                     dir, ui_sizes[i]);
            snprintf(def_bold[i], sizeof def_bold[i], "%s/notosans-bold-%d.ukf",
                     dir, ui_sizes[i]);
            snprintf(def_cjk[i], sizeof def_cjk[i],
                     "%s/notosanscjk-regular-%d.ukf", dir, ui_sizes[i]);
            snprintf(def_cjk_bold[i], sizeof def_cjk_bold[i],
                     "%s/notosanscjk-bold-%d.ukf", dir, ui_sizes[i]);
            uk_font_size_config *z = &cfg.sizes[cfg.size_count++];
            z->px = (uint32_t)ui_sizes[i];
            z->font_paths[z->font_count++] = def_ui[i];
            z->font_paths[z->font_count++] = def_cjk[i];
            z->font_paths[z->font_count++] = def_uni;
            z->font_paths[z->font_count++] = def_upper;
            /* --bold-font alone replaces the bold face at every size. */
            for (uint32_t k = 0; k < cfg.bold_font_count; k++)
                z->bold_font_paths[z->bold_font_count++] =
                    cfg.bold_font_paths[k];
            if (!cfg.bold_font_count) {
                z->bold_font_paths[z->bold_font_count++] = def_bold[i];
                z->bold_font_paths[z->bold_font_count++] = def_cjk_bold[i];
            }
        }
        if (cfg.default_px == 0)
            cfg.default_px = UKIYOE_UI_PX;
    }

    char path[256];
    if (uk_transport_path(display, path, sizeof path) < 0) {
        fprintf(stderr, "ukiyoe: cannot form a socket path "
                        "(the name is too long)\n");
        return 1;
    }
    cfg.socket_path = path;

    if (!backend) {
        const char *x = getenv("DISPLAY"), *wl = getenv("WAYLAND_DISPLAY");
        bool host = (x && *x) || (wl && *wl);
        backend = UKIYOE_HAVE_BELKA ? "belka"
                  : (UKIYOE_HAVE_SDL && host) ? "sdl"
                  : (UKIYOE_HAVE_KMS && !host) ? "kms" : "headless";
    }
    uk_backend *b;
    if (!strcmp(backend, "headless")) {
        b = uk_backend_headless_create(width, height);
    } else if (!strcmp(backend, "sdl")) {
        b = uk_backend_sdl_create(width, height, scale);
    } else if (!strcmp(backend, "kms")) {
        b = uk_backend_kms_create(&kb);
    } else if (!strcmp(backend, "belka")) {
        b = uk_backend_belka_create(&kb);
    } else {
        usage();
        return 2;
    }
    if (!b) {
        if (!strcmp(backend, "kms") || !strcmp(backend, "belka"))
            fprintf(stderr, "ukiyoe: cannot start the %s backend\n",
                    backend);
        else
            fprintf(stderr, "ukiyoe: cannot start the %s backend at %dx%d\n",
                    backend, width, height);
        return 1;
    }
    g_server = uk_server_create(&cfg, b);
    if (!g_server)
        return 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int rc = uk_server_run(g_server);
    if (dump && dump_ppm(dump, uk_server_last_frame(g_server)) != 0)
        fprintf(stderr, "ukiyoe: cannot write %s\n", dump);
    uk_server_destroy(g_server);
    return rc == 0 ? 0 : 1;
}
