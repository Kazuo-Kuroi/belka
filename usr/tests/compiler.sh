#!/bin/sh
# Copyright (c) 2026 Setsuna Software L.C.
# Created: 2026-11-18
# SPDX-License-Identifier: MIT
# Sourced by utiltest.sh with its check/status helpers and temporary directory.

echo "compilertest: C driver, linking, and TLS"
status "static exec regression compile" 0 gcc -static \
    "${COMPILER_EXEC_SOURCE:-/usr/tests/exectest.c}" -o exec-static
status "static exec regression" 0 ./exec-static "$PWD"
check "GCC target" x86_64-unknown-belka gcc -dumpmachine
check "GCC version" 14.2.0 gcc -dumpfullversion
cat > compiler-c.c <<'C'
#include <stdio.h>
#include <stdint.h>
#ifndef __belka__
#error Belka target macro is missing
#endif
typedef char pointer_is_64_bits[sizeof(void *) == 8 ? 1 : -1];
int main(void)
{
        volatile uint64_t value = 294;
        printf("C target %lu\n", (unsigned long)(value / 7));
        return 0;
}
C
status "native C99 compile" 0 gcc -std=c99 -Werror -O2 compiler-c.c -o compiler-c
check "native C99 executable" 'C target 42' ./compiler-c
cat > c99-driver.c <<'C'
#if !defined(__STDC_VERSION__) || __STDC_VERSION__ != 199901L
#error c99 must select ISO C99
#endif
#ifdef CONTROL
#error -U must override -D
#endif
int main(void) { return 0; }
C
status "c99 compile separated options" 0 c99 -U CONTROL -D CONTROL=1 \
    -O 1 -c c99-driver.c
status "c99 link with libm and XSI networking" 0 c99 -s -o c99-driver \
    c99-driver.o -l m -l xnet
status "c99 execute" 0 ./c99-driver
cat > c99-yacc.y <<'Y'
%{
int yylex(void);
void yyerror(const char *);
%}
%%
input: ;
%%
int yylex(void) { return 0; }
Y
status "yacc for liby" 0 yacc c99-yacc.y
status "c99 link with liby" 0 c99 -o c99-yacc y.tab.c -l y
status "liby default main" 0 ./c99-yacc
cat > c99-magic.c <<'C'
#include <magic.h>
#include <string.h>
int main(void)
{
        magic_t cookie = magic_open(MAGIC_NONE);
        const char *result;
        int status;

        if (!cookie || magic_load(cookie, 0))
                return 1;
        result = magic_file(cookie, "/bin/sh");
        status = !result || !strstr(result, "ELF");
        magic_close(cookie);
        return status;
}
C
status "c99 link with libmagic" 0 c99 -o c99-magic c99-magic.c -l magic
status "libmagic default database" 0 ./c99-magic
cat > compiler-curses.c <<'C'
#include <curses.h>
#include <term.h>
#include <iconv.h>
#include <stdio.h>
#ifndef __STDC_ISO_10646__
#error wchar_t is Unicode, and libc must say so
#endif
int main(void)
{
        SCREEN *s;
        FILE *out = fopen("compiler-curses.out", "w");
        int error;

        if (out == NULL || setupterm("vt100", 1, &error) != 0)
                return 1;
        if (tigetnum("cols") != 80)
                return 2;
        if ((s = newterm((char *)"vt100", out, stdin)) == NULL)
                return 3;
        if (mvaddstr(2, 3, "belka") == ERR || refresh() == ERR)
                return 4;
        if ((mvinch(2, 3) & A_CHARTEXT) != 'b')
                return 5;
        endwin();
        delscreen(s);
        return 0;
}
C
status "curses in C" 0 gcc -Wall -Werror compiler-curses.c \
    $(pkg-config --cflags --libs curses) -o compiler-curses
status "curses in C++" 0 g++ -x c++ -Wall -Werror compiler-curses.c \
    -x none $(pkg-config --cflags --libs curses) -o compiler-cursesxx
status "curses program" 0 ./compiler-curses
status "curses drew the text" 0 grep -q belka compiler-curses.out
status "native static C compile" 0 gcc -std=c99 -O2 -static compiler-c.c -o compiler-static
check "native static C executable" 'C target 42' ./compiler-static
status "native compiler pipes" 0 gcc -pipe -O2 compiler-c.c -o compiler-pipe
check "native piped compile" 'C target 42' ./compiler-pipe
status "native PIE compile" 0 gcc -fPIE -pie -O2 compiler-c.c -o compiler-pie
check "native PIE executable" 'C target 42' ./compiler-pie
cat > compiler-readonly.c <<'C'
#define _POSIX_C_SOURCE 200112L
#include <signal.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>
const char readonly_message[] = "read-only";
void write_readonly(const char *);
long signed_textrel(void);
uint32_t unsigned_textrel(void);
int main(void)
{
        int status;
        pid_t child;
        if (signed_textrel() != -1 || unsigned_textrel() != UINT32_MAX)
                return 1;
        child = fork();
        if (child < 0)
                return 2;
        if (child == 0) {
                write_readonly(readonly_message);
                _exit(99);
        }
        if (waitpid(child, &status, 0) != child)
                return 3;
        return !(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}
C
cat > compiler-readonly.s <<'ASM'
.text
.globl write_readonly
.type write_readonly,@function
write_readonly:
        movb $88, (%rdi)
        ret
.weak missing_textrel_symbol
.globl signed_textrel
.type signed_textrel,@function
signed_textrel:
        movq $missing_textrel_symbol-1, %rax
        ret
.globl unsigned_textrel
.type unsigned_textrel,@function
unsigned_textrel:
        movl $missing_textrel_symbol+0xffffffff, %eax
        ret
.section .note.GNU-stack,"",@progbits
ASM
status "native narrow relocations compile" 0 gcc compiler-readonly.c compiler-readonly.s -o compiler-readonly
status "native text protection and narrow relocations" 0 ./compiler-readonly

cat > compiler-dso.c <<'C'
/* Exercise GNU TLS code generation in a shared object. */
static __thread int counter = 40;
int next_value(void);
int next_value(void) { return ++counter; }
C
cat > compiler-dso-main.c <<'C'
#include <stdio.h>
int next_value(void);
int main(void)
{
        int first = next_value();
        int second = next_value();
        printf("TLS %d %d\n", first, second);
        return 0;
}
C
status "native shared object" 0 gcc -fPIC -shared compiler-dso.c -o libcompiler-test.so
status "native DSO client" 0 gcc compiler-dso-main.c -L. -lcompiler-test -Wl,-R,"$PWD" -o compiler-dso
check "native DSO TLS" 'TLS 41 42' ./compiler-dso
if command -v objcopy >/dev/null 2>&1; then
        status "native object compile" 0 gcc -g -c compiler-c.c -o compiler-object.o
        status "native object inspection" 0 readelf -h compiler-object.o
        status "native object disassembly" 0 objdump -d compiler-object.o
        status "native object copy" 0 objcopy --strip-debug compiler-object.o compiler-copy.o
        status "native stripped object link" 0 gcc compiler-copy.o -o compiler-object
        check "native copied object executable" 'C target 42' ./compiler-object
        status "native strip object" 0 strip --strip-debug compiler-object.o
        status "native stripped object relink" 0 gcc compiler-object.o -o compiler-stripped
        check "native stripped object executable" 'C target 42' ./compiler-stripped
fi
# The link-editor merges string sections into one it makes. Here the last
# of them is a .gnu.linkonce one, as libstdc++'s are; the merged section
# took its name and was dropped as that group's copy, strings and all.
cat > merge-a.c <<'C'
#include <stdio.h>
const char *linkonce_str(void);
int main(void)
{
        printf("%s %s %s\n", "merge one", linkonce_str(), "merge two");
        return 0;
}
C
cat > merge-b.s <<'A'
        .section .gnu.linkonce.r.belka_merge.str1.1,"aMS",@progbits,1
.Lstr:  .string "linkonce"
        .text
        .globl  linkonce_str
linkonce_str:
        movl    $.Lstr, %eax
        ret
A
status "merged strings with a linkonce section last" 0 \
    gcc -O2 merge-a.c merge-b.s -o merge-strings
check "merged strings kept" 'merge one linkonce merge two' ./merge-strings
# A library gone: the program interpreter names it and exits with 127,
# and dlopen() of a library that needs it fails and loads nothing.
echo 'int gone(void) { return 7; }' > gone.c
echo 'int gone(void); int need(void) { return gone() * 6; }' > need.c
cat > need-main.c <<'C'
int need(void);
int main(void) { return need() == 42 ? 0 : 1; }
C
cat > need-dl.c <<'C'
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
        const char *e;
        int i;
        for (i = 0; i < 2; i++) {
                if (dlopen(argv[1], RTLD_NOW) != NULL)
                        return 1;
                e = dlerror();
                if (e == NULL || strstr(e, "libgone.so.1") == NULL)
                        return 2;
        }
        if (dlopen(argv[1], RTLD_NOW | RTLD_NOLOAD) != NULL)
                return 3;
        void *h = dlopen(argv[2], RTLD_NOW);
        if (h == NULL || dlsym(h, "next_value") == NULL)
                return 4;
        puts("dlopen failed cleanly");
        return 0;
}
C
status "missing library: libraries" 0 sh -c \
    'gcc -fPIC -shared gone.c -Wl,-h,libgone.so.1 -o libgone.so.1 &&
     gcc -fPIC -shared need.c libgone.so.1 -Wl,-R,"$PWD" -o libneed.so'
status "missing library: programs" 0 sh -c \
    'gcc need-main.c -L. -lneed libgone.so.1 -Wl,-R,"$PWD" -o need-main &&
     gcc need-dl.c -o need-dl'
status "missing library: present" 0 ./need-main
rm -f libgone.so.1
status "missing library: exit status" 127 ./need-main
check "missing library: message" \
    "ld.so.1: ./need-main: libgone.so.1: not found (needed by ./need-main)" \
    sh -c './need-main 2>&1; :'
check "missing library: dlopen" 'dlopen failed cleanly' \
    ./need-dl "$PWD/libneed.so" "$PWD/libcompiler-test.so"
echo "compilertest: C++ exceptions and threads"
cat > compiler-cpp.cc <<'CPP'
#include <cstdio>
#include <numeric>
#include <stdexcept>
#include <vector>
static int destroyed;
struct guard { ~guard() { ++destroyed; } };
int main()
{
        std::vector<int> values {1, 2, 3};
        try {
                guard cleanup;
                throw std::runtime_error("Belka");
        } catch (const std::runtime_error &) {
                std::printf("C++ %d %d\n", destroyed,
                    std::accumulate(values.begin(), values.end(), 0));
        }
        return destroyed != 1;
}
CPP
status "native C++17 compile" 0 g++ -std=c++17 -O2 compiler-cpp.cc -o compiler-cpp
check "native C++ exceptions" 'C++ 1 6' ./compiler-cpp
status "native static C++ compile" 0 g++ -std=c++17 -static compiler-cpp.cc -o compiler-cpp-static
check "native static C++ exceptions" 'C++ 1 6' ./compiler-cpp-static
cat > compiler-lifetime.cc <<'CPP'
#include <cstdio>
static int initialized;
struct lifetime {
        lifetime() { initialized = 42; }
        ~lifetime() { std::puts("global destructor"); }
};
static lifetime object;
int main()
{
        std::printf("global constructor %d\n", initialized);
        return initialized != 42;
}
CPP
status "native C++ lifetime compile" 0 g++ compiler-lifetime.cc -o compiler-lifetime
check "native C++ global lifetime" 'global constructor 42
global destructor' ./compiler-lifetime
status "native static C++ lifetime compile" 0 g++ -static compiler-lifetime.cc -o compiler-lifetime-static
check "native static C++ global lifetime" 'global constructor 42
global destructor' ./compiler-lifetime-static
cat > compiler-thread.cc <<'CPP'
#include <cstdio>
#include <thread>
static thread_local int value = 7;
int main()
{
        int observed = 0;
        std::thread worker([&] { observed = ++value; });
        worker.join();
        std::printf("thread TLS %d %d\n", observed, value);
        return 0;
}
CPP
status "native C++ thread compile" 0 g++ -std=c++17 -pthread compiler-thread.cc -o compiler-thread
check "native C++ thread TLS" 'thread TLS 8 7' ./compiler-thread
echo "compilertest: shared C++ runtime"
# With a static runtime each shared object had its own unwinder, so an
# exception could not leave the object that threw it.
cat > compiler-cxxlib.cc <<'CPP'
#include <stdexcept>
#include <string>
void cxxlib_throw(const std::string &why)
{
        throw std::runtime_error("from library: " + why);
}
void cxxlib_call(void (*fn)())
{
        try {
                fn();
        } catch (const std::logic_error &e) {
                throw std::runtime_error(std::string("rethrown: ") +
                    e.what());
        }
}
CPP
cat > compiler-cxxmod.cc <<'CPP'
#include <stdexcept>
extern "C" void cxxmod_throw() { throw std::out_of_range("module"); }
CPP
cat > compiler-cxxmain.cc <<'CPP'
#include <cstdio>
#include <dlfcn.h>
#include <stdexcept>
#include <string>
void cxxlib_throw(const std::string &);
void cxxlib_call(void (*)());
static void thrower() { throw std::invalid_argument("main"); }
int main()
{
        int caught = 0;
        try {
                cxxlib_throw("one");
        } catch (const std::runtime_error &e) {
                std::printf("%s\n", e.what());
                caught++;
        }
        try {
                cxxlib_call(thrower);
        } catch (const std::exception &e) {
                std::printf("%s\n", e.what());
                caught++;
        }
        void *h = dlopen("./libcxxmod.so", RTLD_NOW);
        if (h == NULL) {
                std::printf("dlopen: %s\n", dlerror());
                return 1;
        }
        void (*fn)() = reinterpret_cast<void (*)()>(dlsym(h,
            "cxxmod_throw"));
        try {
                fn();
        } catch (const std::out_of_range &e) {
                std::printf("%s\n", e.what());
                caught++;
        }
        dlclose(h);
        return caught != 3;
}
CPP
status "C++ shared library" 0 g++ -shared -fPIC -O2 compiler-cxxlib.cc \
    -o libcxxlib.so
status "C++ loadable module" 0 g++ -shared -fPIC -O2 compiler-cxxmod.cc \
    -o libcxxmod.so
status "C++ program over a C++ library" 0 g++ -O2 compiler-cxxmain.cc \
    -L"$PWD" -Wl,-R,"$PWD" -lcxxlib -o compiler-cxxmain
check "C++ exceptions across shared objects" 'from library: one
rethrown: main
module' ./compiler-cxxmain
echo "compilertest: multiprecision libraries and diagnostics"
cat > compiler-search.c <<'C'
int belka_search_order(void) { return 42; }
C
cat > compiler-search-main.c <<'C'
#include <stdio.h>
extern int belka_search_order(void);
int main(void)
{
        printf("library search %d\n", belka_search_order());
        return 0;
}
C
status "library search object" 0 gcc -c compiler-search.c -o compiler-search.o
status "library search archive" 0 ar rc libm.a compiler-search.o
status "library search index" 0 ranlib libm.a
status "user library precedes system library" 0 gcc compiler-search-main.c \
    -L"$PWD" -lm -o compiler-search
check "user library selected" 'library search 42' ./compiler-search
status "library search cleanup" 0 rm libm.a
cat > compiler-math.c <<'C'
#include <stdio.h>
#include <gmp.h>
#include <mpfr.h>
#include <mpc.h>
int main(void)
{
        mpz_t integer;
        mpfr_t real;
        mpc_t complex_value;
        mpz_init_set_ui(integer, 42);
        mpfr_init2(real, 128);
        mpc_init2(complex_value, 128);
        mpfr_set_z(real, integer, MPFR_RNDN);
        mpc_set_fr(complex_value, real, MPC_RNDNN);
        printf("multiprecision %lu\n",
            mpfr_get_ui(mpc_realref(complex_value), MPFR_RNDN));
        mpc_clear(complex_value);
        mpfr_clear(real);
        mpz_clear(integer);
        return 0;
}
C
status "native multiprecision compile" 0 gcc compiler-math.c -lmpc -lmpfr -lgmp -lm -o compiler-math
check "native GMP MPFR MPC" 'multiprecision 42' ./compiler-math
printf 'int main(void) { return missing_identifier; }\n' > compiler-invalid.c
status "native compiler error" 1 gcc -fsyntax-only compiler-invalid.c
printf 'extern int missing_function(void); int main(void) { return missing_function(); }\n' > compiler-missing.c
status "native linker error" 1 gcc compiler-missing.c -o compiler-missing
