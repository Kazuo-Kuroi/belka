#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# Write zsh's prototype files for one source file, without zsh's own
# makepro.awk: every declaration that follows a line holding only "/**/"
# is declared again, static ones in the .pro file (included by the
# source file itself) and the others, as extern, in the .epro file
# (included through the module's .mdh). A preprocessor line right after
# "/**/" goes into both, so conditional declarations stay conditional.
#
# Belka links every module into the shell, so mod_export (which marks
# what a dynamically loaded module may import) is dropped, and so are
# initialisers. The varargs macros become their prototype forms
# (VA_ALIST1 to VA_ALIST_PROTO1, VA_DCL removed), as zsh_system.h asks.
# A function's parameter list is written as zsh writes it, "name
# _((args))": the "_" keeps a function-like macro of the same name
# (zsh.h has some) from expanding in the prototype.
#
# usage: awk -v guard=Src_Zle_complist -v epro=F.epro -v pro=F.pro \
#            -f zsh-makepro.awk F.c
#

BEGIN {
        if (guard == "" || epro == "" || pro == "") {
                print "zsh-makepro.awk: guard, epro and pro must be set" > "/dev/stderr"
                failed = 1
                exit 1
        }
        print "/* Generated automatically */" > epro
        printf "#ifndef have_%s_globals\n#define have_%s_globals\n\n", guard, guard > epro
        print "/* Generated automatically */" > pro
}

# Strip complete comments from s; return "" in place of s while a
# comment is still open (the caller reads on).
function uncomment(s) {
        while (match(s, /\/\*/)) {
                rest = substr(s, RSTART + 2)
                if (!match(rest, /\*\//))
                        return ""
                s = substr(s, 1, index(s, "/*") - 1) " " substr(rest, RSTART + 2)
        }
        return s
}

# Remove "= initialiser" from each top-level declarator of a variable
# declaration, keeping the commas that separate declarators.
function noinit(s,    out, i, c, depth, skipping) {
        out = ""
        depth = 0
        skipping = 0
        for (i = 1; i <= length(s); i++) {
                c = substr(s, i, 1)
                if (c == "(" || c == "[")
                        depth++
                else if (c == ")" || c == "]")
                        depth--
                if (depth == 0 && c == "=") {
                        skipping = 1
                        continue
                }
                if (depth == 0 && c == ",")
                        skipping = 0
                if (!skipping)
                        out = out c
        }
        return out
}

# Write the parameter list that ends a function declaration as
# " _((...))".
function wrapargs(s,    i, c, depth, head) {
        if (substr(s, length(s), 1) != ")")
                return s
        depth = 0
        for (i = length(s); i > 0; i--) {
                c = substr(s, i, 1)
                if (c == ")")
                        depth++
                else if (c == "(" && --depth == 0)
                        break
        }
        if (i == 0)
                return s
        head = substr(s, 1, i - 1)
        sub(/ +$/, "", head)
        return head " _(" substr(s, i) ")"
}

/^\/\*\*\/$/ {
        decl = ""
        raw = ""
        for (;;) {
                if ((getline line) <= 0) {
                        printf "zsh-makepro.awk: %s: end of file after /**/\n", FILENAME > "/dev/stderr"
                        failed = 1
                        exit 1
                }
                if (raw == "" && line ~ /^[ \t]*#/) {
                        print line > epro
                        print line > pro
                        next
                }
                raw = raw " " line
                decl = uncomment(raw)
                if (decl == "" && raw ~ /\/\*/)
                        continue
                if (decl ~ /[{;]/)
                        break
        }
        isfunc = decl ~ /\)[ \t]*(VA_DCL[ \t]*)?\{/
        sub(/[ \t]*[{;].*$/, "", decl)
        gsub(/[ \t]+/, " ", decl)
        sub(/^ /, "", decl)
        sub(/ $/, "", decl)
        if (isfunc) {
                sub(/ ?VA_DCL$/, "", decl)
                gsub(/VA_ALIST/, "VA_ALIST_PROTO", decl)
                decl = wrapargs(decl)
        } else {
                decl = noinit(decl)
                sub(/ +$/, "", decl)
        }
        isstatic = (" " decl " ") ~ / static /
        gsub(/(^| )mod_export( |$)/, " ", decl)
        sub(/^ /, "", decl)
        if (isstatic)
                print decl ";" > pro
        else
                print "extern " decl ";" > epro
}

END {
        if (failed)
                exit 1
        printf "\n#endif /* !have_%s_globals */\n", guard > epro
}
