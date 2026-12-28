/* SPDX-License-Identifier: MIT */
/*
 * ukdm_belka.c - ukdm's platform on Belka: the display driver, skld -S,
 * started on a socket only root may use, and ukdm connected to it with
 * libdisplay. The session is handed ukdm's connection as descriptor 3,
 * named by DSP_FD (libdisplay's dsp_open(NULL) takes it); the driver takes
 * one client, so no other process can take the display meanwhile.
 *
 * If the driver ends, it is started again, no sooner than five seconds
 * after its last start; one that does not answer for ten seconds is
 * stopped and started again.
 *
 * Settings: driver (the command, split at blanks, to which "-p socket" is
 * added), socket, and log (the driver's output, without -f).
 */

#define _DEFAULT_SOURCE

#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "ukdm.h"

#define SESSION_FD      3

static struct {
    char    driver[256];
    char    socket[108];
    char    log[256];
} conf = {
    "/usr/sbin/skld -S", DSP_SOCKET, "/var/log/ukdm.log",
};

static pid_t driver = -1;
static time_t driver_started;

int plat_setting(const char *key, const char *val)
{
    static const struct {
        const char      *key;
        char            *val;
        size_t          size;
    } keys[] = {
        { "driver", conf.driver, sizeof(conf.driver) },
        { "socket", conf.socket, sizeof(conf.socket) },
        { "log", conf.log, sizeof(conf.log) },
    };

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        if (strcmp(key, keys[i].key) == 0) {
            if (strlen(val) >= keys[i].size)
                return -1;
            strcpy(keys[i].val, val);
            return 1;
        }
    return 0;
}

int plat_check(const char *config)
{
    if (conf.driver[0] == '\0' || conf.socket[0] == '\0') {
        fprintf(stderr, "%s: %s: no driver or socket\n", prog, config);
        return -1;
    }
    return 0;
}

const char *plat_hostname(void)
{
    return "Belka";
}

const char *plat_runtime(void)
{
    return "/var/run/user";
}

static void start_driver(void)
{
    char cmd[sizeof(conf.driver)], *argv[34];
    int argc = 0, fd;
    time_t now = time(NULL);

    if (driver_started != 0 && now - driver_started < 5)
        sleep((unsigned int)(5 - (now - driver_started)));
    driver_started = time(NULL);
    strcpy(cmd, conf.driver);
    for (char *t = strtok(cmd, " \t"); t != NULL && argc < 31;
         t = strtok(NULL, " \t"))
        argv[argc++] = t;
    argv[argc++] = "-p";
    argv[argc++] = conf.socket;
    argv[argc] = NULL;
    if ((driver = fork()) < 0) {
        say(LOG_ERR, "the driver: %s", strerror(errno));
        return;
    }
    if (driver > 0)
        return;
    if (!foreground && (fd = open(conf.log, O_WRONLY | O_CREAT |
                                  O_APPEND, 0640)) >= 0) {
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
    }
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    execv(argv[0], argv);
    fprintf(stderr, "%s: %s: %s\n", prog, argv[0], strerror(errno));
    _exit(127);
}

static void stop_driver(void)
{
    int st;

    if (driver <= 0)
        return;
    kill(driver, SIGTERM);
    for (int i = 0; i < 100; i++) {
        if (waitpid(driver, &st, WNOHANG) == driver) {
            driver = -1;
            return;
        }
        usleep(50000);
    }
    kill(driver, SIGKILL);
    (void)waitpid(driver, &st, 0);
    driver = -1;
}

int plat_lost(void)
{
    int st;

    if (driver > 0 && waitpid(driver, &st, WNOHANG) == driver) {
        say(LOG_ERR, "the driver ended (%s %d)", WIFEXITED(st) ?
            "status" : "signal", WIFEXITED(st) ? WEXITSTATUS(st) :
            WTERMSIG(st));
        driver = -1;
    }
    return driver <= 0;
}

int plat_reaped(pid_t pid, int status)
{
    (void)status;
    if (pid != driver)
        return 0;
    driver = -1;
    return 1;
}

struct dsp *plat_connect(void)
{
    for (;;) {
        if (stopping)
            return NULL;
        if (plat_lost())
            start_driver();
        for (int i = 0; i < 100 && !stopping; i++) {
            struct dsp *d = dsp_open(conf.socket);

            if (d != NULL)
                return d;
            if (plat_lost())
                break;
            usleep(100000);
        }
        /* Not answering, or held: started again. */
        if (!plat_lost()) {
            say(LOG_ERR, "the driver does not answer; "
                "starting it again");
            stop_driver();
        }
    }
}

int plat_session(struct dsp *d,
                 void (*add)(const char *name, const char *val))
{
    int dfd = dsp_fd(d);
    char num[16];

    if (dfd != SESSION_FD) {
        if (dup2(dfd, SESSION_FD) < 0)
            _exit(1);
        close(dfd);
    } else {
        (void)fcntl(SESSION_FD, F_SETFD, 0);
    }
    snprintf(num, sizeof(num), "%d", SESSION_FD);
    add(DSP_FD_ENV, num);
    return SESSION_FD + 1;
}

const char *plat_tty(void)
{
    return NULL;
}

const char *plat_seat(void)
{
    return NULL;
}

int plat_vt(void)
{
    return 0;
}

void plat_stop(void)
{
    stop_driver();
}

const char *plat_devices(void)
{
    return "/dev/input";
}

int plat_probe(void)
{
    printf("driver: %s -p %s\n", conf.driver, conf.socket);
    return 0;
}
