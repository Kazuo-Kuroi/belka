/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-12-02
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>

void yyerror(const char *);

void
yyerror(const char *message)
{
        fprintf(stderr, "%s\n", message);
}
