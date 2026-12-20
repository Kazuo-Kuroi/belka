#
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-12-20
# SPDX-License-Identifier: MIT
#
# Write zsh's module glue from its module description (.mdd) files,
# without zsh's mkmakemod.sh and mkbltnmlst.sh. Belka links every module
# it builds into the shell, so this writes, into the directory "out":
#
#   NAME.mdh        for each .mdd: the module's header, which renames
#                   its boot_, setup_ ... entry points after the module,
#                   includes the headers of the modules it depends on and
#                   its own, and the .epro prototypes of its objects;
#   bltinmods.list  the code init.c runs to register each module and,
#                   for those loaded by default, their autoloaded
#                   features and dependencies;
#   zshxmods.h      LINKED_XMOD_ for each module loaded by default.
#
# The .mdd files are given in registration order, zsh/main first. Only
# the shell assignments before a .mdd file's ":<<\Make" line are read:
# name, load, moddeps, nozshdep, autofeatures, autofeatures_emu, headers
# and objects. Values may be quoted with ', " or ` and span lines.
#
# usage: awk -v out=DIR -f zsh-modules.awk zsh.mdd Builtins/rlimits.mdd ...
#

BEGIN {
        if (out == "") {
                print "zsh-modules.awk: out must be set" > "/dev/stderr"
                failed = 1
                exit 1
        }
        nmods = 0
}

FNR == 1 {
        if (nmods > 0)
                parse(text)
        nmods++
        base = FILENAME
        sub(/^.*\//, "", base)
        sub(/\.mdd$/, "", base)
        file[nmods] = base
        text = ""
        inmake = 0
}

/^:<<\\Make/ { inmake = 1 }
!inmake { text = text $0 "\n" }

# Split one .mdd file's assignments into val[nmods, key].
function parse(s,    i, c, key, value, q, n) {
        n = length(s)
        i = 1
        while (i <= n) {
                c = substr(s, i, 1)
                if (c == "#") {
                        while (i <= n && substr(s, i, 1) != "\n")
                                i++
                        continue
                }
                if (c !~ /[A-Za-z_]/) {
                        i++
                        continue
                }
                key = ""
                while (i <= n && substr(s, i, 1) ~ /[A-Za-z_0-9]/) {
                        key = key substr(s, i, 1)
                        i++
                }
                if (substr(s, i, 1) != "=") {
                        while (i <= n && substr(s, i, 1) != "\n")
                                i++
                        continue
                }
                i++
                value = ""
                while (i <= n) {
                        c = substr(s, i, 1)
                        if (c == "'" || c == "\"" || c == "`") {
                                q = c
                                i++
                                while (i <= n && substr(s, i, 1) != q) {
                                        if (q == "\"" && substr(s, i, 2) == "\\\n") {
                                                value = value " "
                                                i += 2
                                                continue
                                        }
                                        value = value substr(s, i, 1)
                                        i++
                                }
                                i++
                        } else if (substr(s, i, 2) == "\\\n") {
                                value = value " "
                                i += 2
                        } else if (c ~ /[ \t\n;]/) {
                                break
                        } else {
                                value = value c
                                i++
                        }
                }
                gsub(/[ \t\n]+/, " ", value)
                sub(/^ /, "", value)
                sub(/ $/, "", value)
                val[nmods, key] = value
        }
}

# zsh's quoting of module names in C identifiers.
function qname(m) {
        gsub(/Q/, "Qq", m)
        gsub(/_/, "Qu", m)
        gsub(/\//, "Qs", m)
        return m
}

function words(s, a) {
        return split(s, a, " ")
}

END {
        if (failed)
                exit 1
        parse(text)
        for (m = 1; m <= nmods; m++)
                bymod[val[m, "name"]] = m

        for (m = 1; m <= nmods; m++)
                writemdh(m)

        list = out "/bltinmods.list"
        xmods = out "/zshxmods.h"
        printf "" > list
        printf "" > xmods
        for (m = 1; m <= nmods; m++) {
                if (val[m, "load"] != "yes")
                        continue
                name = val[m, "name"]
                printf "#define LINKED_XMOD_%s 1\n", qname(name) > xmods
                printf "/* linked-in known module `%s' */\n", name > list
                autofeatures(m, name)
                nd = words(val[m, "moddeps"], deps)
                for (d = 1; d <= nd; d++)
                        printf "  add_dep(\"%s\", \"%s\");\n", name, deps[d] > list
        }
        print "" > list
        for (m = 1; m <= nmods; m++)
                register(m)
}

function autofeatures(m, name,    nf, f, feat, ne, emu) {
        nf = words(val[m, "autofeatures"], feat)
        if (nf == 0)
                return
        ne = words(val[m, "autofeatures_emu"], emu)
        if (ne > 0) {
                print "  {" > list
                print "    char *zsh_features[] = {" > list
                for (f = 1; f <= nf; f++)
                        printf "      \"%s\",\n", feat[f] > list
                print "      NULL" > list
                print "    };" > list
                print "    char *emu_features[] = {" > list
                for (f = 1; f <= ne; f++)
                        printf "      \"%s\",\n", emu[f] > list
                print "      NULL" > list
                print "    };" > list
                printf "    autofeatures(\"zsh\", \"%s\",\n", name > list
                print "       EMULATION(EMULATE_ZSH) ? zsh_features : emu_features,"> list
                print "       0, 1);" > list
                print "  }" > list
        } else {
                print "  if (EMULATION(EMULATE_ZSH)) {" > list
                print "    char *features[] = {" > list
                for (f = 1; f <= nf; f++)
                        printf "      \"%s\",\n", feat[f] > list
                print "      NULL" > list
                print "    };" > list
                printf "    autofeatures(\"zsh\", \"%s\", features, 0, 1);\n", name > list
                print "  }" > list
        }
}

function register(m,    name, q, nd, d, deps) {
        name = val[m, "name"]
        q = qname(name)
        nd = words(val[m, "moddeps"], deps)
        for (d = 1; d <= nd; d++) {
                if (!(deps[d] in bymod)) {
                        printf "zsh-modules.awk: %s depends on %s, which is not built\n", name, deps[d] > "/dev/stderr"
                        failed = 1
                        exit 1
                }
        }
        printf "/* linked-in module `%s' */\n", name > list
        print "    {" > list
        printf "        extern int setup_%s(Module);\n", q > list
        printf "        extern int boot_%s(Module);\n", q > list
        printf "        extern int features_%s(Module, char ***);\n", q > list
        printf "        extern int enables_%s(Module, int **);\n", q > list
        printf "        extern int cleanup_%s(Module);\n", q > list
        printf "        extern int finish_%s(Module);\n\n", q > list
        printf "        register_module(\"%s\",\n", name > list
        printf "                        setup_%s,\n", q > list
        printf "                        features_%s,\n", q > list
        printf "                        enables_%s,\n", q > list
        printf "                        boot_%s,\n", q > list
        printf "                        cleanup_%s, finish_%s);\n", q, q > list
        print "    }" > list
}

function writemdh(m,    f, name, q, nd, d, deps, dm, nh, h, hdrs, no, o, objs, obj) {
        name = val[m, "name"]
        q = qname(name)
        f = out "/" file[m] ".mdh"
        print "/* Generated automatically */" > f
        printf "#ifndef have_%s_module\n#define have_%s_module\n\n", q, q > f
        printf "# ifndef IMPORTING_MODULE_%s\n", q > f
        printf "#  define boot_ boot_%s\n", q > f
        printf "#  define cleanup_ cleanup_%s\n", q > f
        printf "#  define features_ features_%s\n", q > f
        printf "#  define enables_ enables_%s\n", q > f
        printf "#  define setup_ setup_%s\n", q > f
        printf "#  define finish_ finish_%s\n", q > f
        printf "# endif /* !IMPORTING_MODULE_%s */\n\n", q > f

        nd = words(val[m, "moddeps"], deps)
        if (val[m, "nozshdep"] == "")
                deps[++nd] = "zsh/main"
        for (d = 1; d <= nd; d++) {
                if (!(deps[d] in bymod))
                        continue
                dm = bymod[deps[d]]
                printf "# define IMPORTING_MODULE_%s 1\n", qname(deps[d]) > f
                printf "# include \"%s.mdh\"\n", file[dm] > f
        }

        nh = words(val[m, "headers"], hdrs)
        for (h = 1; h <= nh; h++)
                printf "# include \"%s\"\n", hdrs[h] > f

        print "# define mod_import_variable" > f
        print "# define mod_import_function" > f
        no = words(val[m, "objects"], objs)
        for (o = 1; o <= no; o++) {
                obj = objs[o]
                sub(/\.o$/, "", obj)
                printf "# include \"%s.epro\"\n", obj > f
        }
        print "# ifndef mod_export" > f
        print "#  define mod_export" > f
        print "# endif" > f
        printf "\n#endif /* !have_%s_module */\n", q > f
        close(f)
}
