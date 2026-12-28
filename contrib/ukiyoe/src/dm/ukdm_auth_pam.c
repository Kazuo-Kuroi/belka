/* SPDX-License-Identifier: MIT */
/*
 * ukdm_auth_pam.c - logins checked, and sessions opened, through PAM
 * (the "ukdm" service), where PAM is found (Linux). Opening the session
 * runs the service's session modules; pam_systemd among them registers it
 * with logind, on the seat and VT ukdm gives (XDG_SEAT, XDG_VTNR,
 * PAM_TTY), which lets the session's server take the GPU and input
 * through logind, switch VTs, and have its processes ended at logout.
 *
 * The greeter has asked for the login and password already, so PAM's
 * questions are answered from them: a visible prompt gets the login, a
 * hidden one the password. A message PAM gives (an account locked, say)
 * is shown in the greeter.
 *
 * The handle made by auth_check goes with the session's process, which
 * opens the session as root and stays to close it (auth_open, auth_close);
 * ukdm drops its own copy (auth_forget) without ending the session.
 */

#define _DEFAULT_SOURCE

#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <security/pam_appl.h>

#include "ukdm.h"

#ifndef UKDM_PAM_SERVICE
#define UKDM_PAM_SERVICE "ukdm"
#endif

static pam_handle_t *ph;
static const char *ask_login, *ask_pass;
static char said[96];
static int opened;

static int conv(int n, const struct pam_message **msg,
                struct pam_response **resp, void *ud)
{
    struct pam_response *r;

    (void)ud;
    if (n <= 0 || n > PAM_MAX_NUM_MSG ||
        (r = calloc((size_t)n, sizeof(*r))) == NULL)
        return PAM_CONV_ERR;
    for (int i = 0; i < n; i++) {
        const char *answer = NULL;

        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
            answer = ask_pass;
            break;
        case PAM_PROMPT_ECHO_ON:
            answer = ask_login;
            break;
        case PAM_ERROR_MSG:
        case PAM_TEXT_INFO:
            if (msg[i]->msg != NULL)
                snprintf(said, sizeof(said), "%s", msg[i]->msg);
            continue;
        default:
            break;
        }
        if (answer == NULL || (r[i].resp = strdup(answer)) == NULL) {
            for (int j = 0; j < i; j++)
                if (r[j].resp != NULL) {
                    memset(r[j].resp, 0, strlen(r[j].resp));
                    free(r[j].resp);
                }
            free(r);
            return PAM_CONV_ERR;
        }
    }
    *resp = r;
    return PAM_SUCCESS;
}

static void put(const char *name, const char *val)
{
    char s[128];

    if (val == NULL)
        return;
    snprintf(s, sizeof(s), "%s=%s", name, val);
    (void)pam_putenv(ph, s);
}

const char *auth_check(const char *name, const char *pass, struct user *u)
{
    static const struct pam_conv c = { conv, NULL };
    const void *item = NULL;
    struct passwd *pw;
    char vt[16];
    int r;

    auth_forget();
    said[0] = '\0';
    ask_login = name;
    ask_pass = pass;
    if (pam_start(UKDM_PAM_SERVICE, name, &c, &ph) != PAM_SUCCESS) {
        ph = NULL;
        return "Logins are not possible (PAM)";
    }
    if (plat_tty() != NULL)
        (void)pam_set_item(ph, PAM_TTY, plat_tty());
    /* For pam_systemd: the session's seat, VT, class and type. */
    put("XDG_SEAT", plat_seat());
    if (plat_vt() > 0) {
        snprintf(vt, sizeof(vt), "%d", plat_vt());
        put("XDG_VTNR", vt);
    }
    put("XDG_SESSION_CLASS", "user");
    put("XDG_SESSION_TYPE", "unspecified");
    put("XDG_SESSION_DESKTOP", "ukiyoe");
    r = pam_authenticate(ph, 0);
    if (r == PAM_SUCCESS) {
        r = pam_acct_mgmt(ph, 0);
        if (r == PAM_NEW_AUTHTOK_REQD) {
            auth_forget();
            return "Change the password on a terminal first";
        }
        if (r == PAM_ACCT_EXPIRED) {
            auth_forget();
            return "The account has expired";
        }
    }
    ask_login = ask_pass = NULL;
    if (r != PAM_SUCCESS) {
        static char why[96];

        snprintf(why, sizeof(why), "%s",
                 r != PAM_AUTH_ERR && r != PAM_USER_UNKNOWN &&
                 said[0] != '\0' ? said : "Login incorrect");
        auth_forget();
        return why;
    }
    /* A module may have changed the user's name. */
    if (pam_get_item(ph, PAM_USER, &item) != PAM_SUCCESS || item == NULL)
        item = name;
    if ((pw = getpwnam(item)) == NULL) {
        auth_forget();
        return "Login incorrect";
    }
    u->uid = pw->pw_uid;
    u->gid = pw->pw_gid;
    snprintf(u->name, sizeof(u->name), "%s", pw->pw_name);
    snprintf(u->home, sizeof(u->home), "%s", pw->pw_dir);
    snprintf(u->shell, sizeof(u->shell), "%s", pw->pw_shell[0] != '\0' ?
             pw->pw_shell : "/bin/sh");
    return NULL;
}

int auth_open(const struct user *u,
              void (*add)(const char *name, const char *val))
{
    char **env;

    (void)u;
    if (ph == NULL)
        return -1;
    if (pam_setcred(ph, PAM_ESTABLISH_CRED) != PAM_SUCCESS)
        return -1;
    if (pam_open_session(ph, 0) != PAM_SUCCESS) {
        (void)pam_setcred(ph, PAM_DELETE_CRED);
        return -1;
    }
    opened = 1;
    if ((env = pam_getenvlist(ph)) != NULL) {
        for (char **e = env; *e != NULL; e++) {
            char *eq = strchr(*e, '=');

            if (eq != NULL) {
                *eq = '\0';
                add(*e, eq + 1);
            }
            free(*e);
        }
        free(env);
    }
    return 1;
}

void auth_close(void)
{
    if (ph == NULL)
        return;
    if (opened)
        (void)pam_close_session(ph, 0);
    (void)pam_setcred(ph, PAM_DELETE_CRED);
    (void)pam_end(ph, PAM_SUCCESS);
    ph = NULL;
    opened = 0;
}

void auth_forget(void)
{
    if (ph != NULL)
        (void)pam_end(ph, PAM_SUCCESS | PAM_DATA_SILENT);
    ph = NULL;
    ask_login = ask_pass = NULL;
}
