/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-17
 * SPDX-License-Identifier: MIT
 */

#ifndef BELKA_ACCOUNTS_H
#define BELKA_ACCOUNTS_H

#define ACCT_DATABASES 3
#define ACCT_UID_HISTORY ACCT_DATABASES
#define ACCT_GID_HISTORY (ACCT_DATABASES + 1)
#define ACCT_FILES (ACCT_DATABASES + 2)

extern const char *const acct_files[ACCT_FILES];

/* The caller holds the password-file lock between lock and unlock. */
int acct_lock(void);
void acct_unlock(void);
int acct_commit(const char *const [ACCT_FILES]);

#endif
