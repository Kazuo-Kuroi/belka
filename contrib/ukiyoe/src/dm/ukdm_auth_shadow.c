/* SPDX-License-Identifier: MIT */
/*
 * ukdm_auth_shadow.c - logins checked against /etc/passwd and /etc/shadow
 * with crypt (Belka's, or libxcrypt's on Linux). There is no session to
 * open: auth_open and auth_close do nothing.
 *
 * An unknown user's password is still put through crypt, with the same
 * hash method and cost as a real account (root's), so the time a refusal
 * takes does not tell whether the user exists.
 */

#define _DEFAULT_SOURCE

#include <pwd.h>
#include <shadow.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ukdm.h"

#ifdef UKDM_HAVE_CRYPT_H
#include <crypt.h>
#else
/* Belka's crypt (in libcompat) has no header of its own. */
char *crypt(const char *, const char *);
#endif

/* For an unknown user: a hash made as the system makes them. */
static const char *dummy_hash(void)
{
    static char made[256];
    struct spwd *sp;

    if (made[0] != '\0')
        return made;
    sp = getspnam("root");
    if (sp != NULL && sp->sp_pwdp[0] == '$' &&
        strlen(sp->sp_pwdp) < sizeof(made))
        snprintf(made, sizeof(made), "%s", sp->sp_pwdp);
    else    /* root has none: the method Belka uses */
        snprintf(made, sizeof(made), "%s",
                 "$sha1$24680$ukdmdumy$AAAAAAAAAAAAAAAAAAAAAAAAAAAA");
    return made;
}

const char *auth_check(const char *name, const char *pass, struct user *u)
{
    struct passwd *pw = getpwnam(name);
    struct spwd *sp = pw != NULL ? getspnam(name) : NULL;
    const char *dummy = dummy_hash();
    const char *hash = sp != NULL ? sp->sp_pwdp :
        pw != NULL ? pw->pw_passwd : dummy;
    const char *got;
    long today = (long)(time(NULL) / 86400);
    int ok;

    if (hash[0] == '\0')                    /* no password */
        ok = pass[0] == '\0';
    else
        ok = (got = crypt(pass, hash)) != NULL &&
            strcmp(got, hash) == 0 && hash[0] != '*' &&
            hash[0] != '!' && pw != NULL;
    if (!ok || pw == NULL)
        return "Login incorrect";
    if (sp != NULL && sp->sp_expire > 0 && today >= sp->sp_expire)
        return "The account has expired";
    if (sp != NULL &&
        (sp->sp_lstchg == 0 ||
         (sp->sp_max > 0 && sp->sp_lstchg > 0 &&
          today > sp->sp_lstchg + sp->sp_max)))
        return "Change the password on a terminal first";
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
    (void)u;
    (void)add;
    return 0;
}

void auth_close(void)
{
}

void auth_forget(void)
{
}
