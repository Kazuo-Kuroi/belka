/*
 * Copyright (c) 2026 Setsuna Software L.C.
 * Created: 2026-11-09
 * SPDX-License-Identifier: MIT
 */

/*
 * The C library test: a program built against mlibc, checking that
 * the library's view of the system matches the kernel's: start-up and
 * the environment, the heap, stdio on files and directories, errno,
 * processes and wait statuses, signals and handlers, time, the thread
 * pointer, the clocks and processor time, pipes and named FIFOs, poll
 * and select, ppoll and pselect, resource limits and getrusage,
 * vectored I/O, record locks, flock and lockf, getopt, mktime's
 * normalising, the *at calls, and getcwd().
 *
 * usage: libctest dir, where dir holds bin/ and is writable. Exits with
 * the number of failed checks.
 */

#define _DEFAULT_SOURCE         /* POSIX, XSI, and the BSD and SVID extras */
#define _POSIX_C_SOURCE 202405L /* mlibc wants it named: renameat, ppoll */

#include <aio.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <iconv.h>
#include <fcntl.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stropts.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

static int failures;
static const char *dir;

#define CHECK(expr)                                                     \
        do {                                                            \
                if (!(expr)) {                                          \
                        printf("libctest: %d: %s\n", __LINE__, #expr);  \
                        failures++;                                     \
                }                                                       \
        } while (0)

static char *
path(const char *rel)
{
        static char buf[4][256];
        static int next;
        char *p = buf[next++ % 4];

        snprintf(p, 256, "%s%s", dir, rel);
        return p;
}

static int
cmp_int(const void *a, const void *b)
{
        int x = *(const int *)a, y = *(const int *)b;

        return x < y ? -1 : x > y;
}

/* Formatting, conversions, and the string functions. */
static void
test_strings(void)
{
        char buf[128];
        int v[] = { 5, -3, 9, 0, 2 };
        char *end;

        snprintf(buf, sizeof(buf), "%d %5s|%-4x|%lld %.3f %c", -42, "ab",
            0xbe, (long long)1 << 40, 2.5, 'z');
        CHECK(strcmp(buf, "-42    ab|be  |1099511627776 2.500 z") == 0);
        CHECK(strtol("  -0x1f", &end, 0) == -31 && *end == '\0');
        CHECK(strtoul("777", NULL, 8) == 511);
        CHECK(strtod("1.5e3", NULL) == 1500.0);
        CHECK(atoi("123abc") == 123);
        qsort(v, 5, sizeof(v[0]), cmp_int);
        CHECK(v[0] == -3 && v[1] == 0 && v[2] == 2 && v[3] == 5 && v[4] == 9);
        CHECK(strstr("belka kernel", "kern") != NULL);
        CHECK(strncmp("abcdef", "abcxyz", 3) == 0);
        CHECK(sscanf("12 ab 3.5", "%d %2s %lf", &v[0], buf, &(double){0}) == 3);
        {
                /* A zero alone is a number; CMake compares numbers so. */
                double d = 1, e = 1;

                CHECK(sscanf("0", "%lg", &d) == 1 && d == 0);
                CHECK(sscanf("-0 0e3", "%lg %lg", &d, &e) == 2 && d == 0 &&
                    e == 0);
                CHECK(sscanf("0.25", "%lf", &d) == 1 && d == 0.25);
                CHECK(sscanf("0x1p4", "%la", &d) == 1 && d == 16);
        }
        CHECK(v[0] == 12 && strcmp(buf, "ab") == 0);
}

/* malloc and friends, small and large, and mmap underneath them. */
static void
test_heap(void)
{
        char *small[64];
        char *big, *p;
        int ok = 1;

        for (int i = 0; i < 64; i++) {
                small[i] = malloc((size_t)i * 13 + 1);
                if (small[i] == NULL)
                        ok = 0;
                else
                        memset(small[i], i, (size_t)i * 13 + 1);
        }
        for (int i = 0; i < 64; i++) {
                if (small[i] != NULL && small[i][i * 13] != (char)i)
                        ok = 0;
                free(small[i]);
        }
        CHECK(ok);
        big = malloc(4 << 20);
        CHECK(big != NULL);
        if (big != NULL) {
                big[0] = 1;
                big[(4 << 20) - 1] = 2;
                p = realloc(big, 8 << 20);
                CHECK(p != NULL && p[0] == 1 && p[(4 << 20) - 1] == 2);
                free(p != NULL ? p : big);
        }
        p = calloc(1000, 4);
        CHECK(p != NULL);
        if (p != NULL) {
                ok = 1;
                for (int i = 0; i < 4000; i++)
                        if (p[i] != 0)
                                ok = 0;
                CHECK(ok);
                free(p);
        }
        p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
            -1, 0);
        CHECK(p != MAP_FAILED);
        if (p != MAP_FAILED) {
                p[8191] = 7;
                /* Advice is a hint: taken, but an unknown kind is not. */
                CHECK(posix_madvise(p, 8192, POSIX_MADV_SEQUENTIAL) == 0);
                CHECK(posix_madvise(p, 8192, 99) == EINVAL);
                CHECK(munmap(p, 8192) == 0);
        }
}

/* The environment and the arguments the kernel passed. */
static void
test_env(int argc, char **argv)
{
        CHECK(argc == 2);
        CHECK(strcmp(argv[0], "libctest") == 0);
        CHECK(getenv("BELKA") != NULL && strcmp(getenv("BELKA"), "1") == 0);
        CHECK(getenv("NOT_SET") == NULL);
        CHECK(setenv("LIBCTEST", "yes", 1) == 0);
        CHECK(strcmp(getenv("LIBCTEST"), "yes") == 0);
        CHECK(unsetenv("LIBCTEST") == 0 && getenv("LIBCTEST") == NULL);
}

/*
 * Temporary names: two of one pattern differ, and none is taken. Then a
 * stream whose descriptor has become a pipe, as a shell's standard
 * output does: a flush must not ask the pipe where it is.
 */
static void
test_tempnames(void)
{
        char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX], d[PATH_MAX], f[PATH_MAX];
        char buf[8];
        struct stat st;
        FILE *fp;
        int fd, p[2];

        strcpy(a, path("/lcXXXXXX"));
        strcpy(b, a);
        strcpy(d, a);
        strcpy(f, a);
        strcpy(c, path("/lcXXX"));
        CHECK(mktemp(a) == a && a[0] == '/' && strcmp(a, d) != 0);
        CHECK(mktemp(b) == b && strcmp(a, b) != 0);
        CHECK(stat(a, &st) == -1 && errno == ENOENT);
        CHECK(mktemp(c) == c && c[0] == '\0');
        CHECK(mkdtemp(d) == d && rmdir(d) == 0);
        fd = mkstemp(f);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        fp = fdopen(fd, "w");
        CHECK(fp != NULL && fputs("one", fp) >= 0 && fflush(fp) == 0);
        CHECK(pipe(p) == 0 && dup2(p[1], fd) == fd);
        CHECK(fputs("two", fp) >= 0 && fflush(fp) == 0 && fflush(fp) == 0);
        CHECK(poll(&(struct pollfd){ .fd = p[0], .events = POLLIN }, 1, 0) == 1 &&
            read(p[0], buf, sizeof(buf)) == 3 && memcmp(buf, "two", 3) == 0);
        CHECK(fclose(fp) == 0 && close(p[0]) == 0 && close(p[1]) == 0);
        CHECK(unlink(f) == 0);
}

/*
 * The built-in UTF-8 locale: C.UTF-8, and any other UTF-8 name there is
 * no locale data for, encodes in UTF-8 and classifies by Unicode; its
 * bytes and its other categories are C's.
 */
static void
test_utf8_locale(void)
{
        static const char e_acute[] = "\xc3\xa9", han[] = "\xe4\xb8\xad";
        char buf[MB_LEN_MAX];
        mbstate_t st;
        wchar_t wc;
        locale_t l;

        CHECK(MB_CUR_MAX == 1 && strcmp(nl_langinfo(CODESET), "UTF-8") != 0);
        CHECK(setlocale(LC_ALL, "C.UTF-8") != NULL);
        CHECK(strcmp(setlocale(LC_ALL, NULL), "C.UTF-8") == 0);
        CHECK(strcmp(nl_langinfo(CODESET), "UTF-8") == 0 && MB_CUR_MAX == 4);
        memset(&st, 0, sizeof(st));
        CHECK(mbrtowc(&wc, e_acute, 2, &st) == 2 && wc == 0xe9);
        CHECK(mbrtowc(&wc, han, 3, &st) == 3 && wc == 0x4e2d);
        CHECK(mbrtowc(&wc, "\xe4\xb8", 2, &st) == (size_t)-2);
        memset(&st, 0, sizeof(st));
        CHECK(mbrtowc(&wc, "\xff", 1, &st) == (size_t)-1 && errno == EILSEQ);
        memset(&st, 0, sizeof(st));
        CHECK(wcrtomb(buf, 0x4e2d, &st) == 3 && memcmp(buf, han, 3) == 0);
        CHECK(iswalpha(0xe9) && iswlower(0xe9) && iswupper(0xc9));
        CHECK(towupper(0xe9) == 0xc9 && towlower(0x391) == 0x3b1);
        CHECK(towlower(0x130) == 'i' && towupper('a') == 'A');
        CHECK(iswalpha(0x4e2d) && iswalpha(0x416) && !iswdigit(0x661));
        CHECK(iswspace(0x3000) && !iswspace(0xa0) && iswprint(0xa0));
        CHECK(iswprint(0x1f600) && !iswprint(0x378) && iswcntrl(0x85));
        CHECK(iswpunct(0xa7) && !iswgraph(' ') && iswprint(' '));
        CHECK(iswctype(0x4e2d, wctype("alpha")) && !iswctype('1', wctype("alpha")));
        /* A byte of a multibyte character is no character of its own. */
        CHECK(!isalpha(0xe9) && toupper(0xe9) == 0xe9 && isalpha('e'));
        /* Its other categories are C's. */
        CHECK(strcmp(nl_langinfo(RADIXCHAR), ".") == 0);

        CHECK(setlocale(LC_ALL, "C") != NULL && MB_CUR_MAX == 1);
        CHECK(strcmp(nl_langinfo(CODESET), "UTF-8") != 0);
        CHECK(setlocale(LC_CTYPE, "en_US.UTF-8") != NULL && MB_CUR_MAX == 4);
        CHECK(strcmp(setlocale(LC_CTYPE, NULL), "en_US.UTF-8") == 0);
        CHECK(setlocale(LC_CTYPE, "de_DE.utf8") != NULL && iswupper(0xc4));
        CHECK(setlocale(LC_ALL, "en_US.ISO-8859-1") == NULL);
        CHECK(setlocale(LC_ALL, "C") != NULL);

        l = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
        CHECK(l != (locale_t)0 && iswalpha_l(0xe9, l) && towupper_l(0xe9, l) == 0xc9);
        CHECK(!iswalpha(0xe9) || MB_CUR_MAX == 1);
        if (l != (locale_t)0)
                freelocale(l);

        CHECK(setenv("LANG", "C.UTF-8", 1) == 0 && unsetenv("LC_ALL") == 0 &&
            unsetenv("LC_CTYPE") == 0);
        CHECK(setlocale(LC_ALL, "") != NULL && MB_CUR_MAX == 4);
        CHECK(setlocale(LC_ALL, "C") != NULL && unsetenv("LANG") == 0);
}

/*
 * fflush() and fseek() give an input stream's read-ahead back to the file,
 * less what ungetc() pushed back, as POSIX has it; gnulib checks this.
 */
static void
test_unget_flush(void)
{
        char f[PATH_MAX], buf[10];
        FILE *fp;
        int fd, c;

        strcpy(f, path("/ufXXXXXX"));
        fd = mkstemp(f);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(write(fd, "hello world\n", 12) == 12 && close(fd) == 0);
        fp = fopen(f, "r");
        CHECK(fp != NULL);
        if (fp == NULL)
                return;
        fd = fileno(fp);
        CHECK(fread(buf, 1, 5, fp) == 5 && lseek(fd, 0, SEEK_CUR) == 12);
        CHECK(fflush(fp) == 0 && fseek(fp, 0, SEEK_CUR) == 0 &&
            lseek(fd, 0, SEEK_CUR) == 5);
        c = fgetc(fp);
        CHECK(c == ' ' && ungetc(c, fp) == c && fflush(fp) == 0 &&
            lseek(fd, 0, SEEK_CUR) == 5 && fgetc(fp) == c);
        c = fgetc(fp);
        CHECK(c == 'w' && ungetc('@', fp) == '@' && ftell(fp) == 6 &&
            fflush(fp) == 0 && fgetc(fp) == c);
        CHECK(ungetc('#', fp) == '#' && fseek(fp, 1, SEEK_CUR) == 0 &&
            fgetc(fp) == 'o');
        CHECK(fclose(fp) == 0 && unlink(f) == 0);
}

/* stdio on a real file, stat, errno, and directory reading. */
static void
test_files(void)
{
        char line[64];
        struct stat st;
        FILE *f;
        DIR *d;
        struct dirent *de;
        int seen_self = 0, seen_hello = 0, n = 0, fd;

        f = fopen(path("/libctest.tmp"), "w");
        CHECK(f != NULL);
        if (f != NULL) {
                for (int i = 0; i < 1000; i++)
                        fprintf(f, "line %d\n", i);
                CHECK(fclose(f) == 0);
        }
        CHECK(stat(path("/libctest.tmp"), &st) == 0);
        CHECK(S_ISREG(st.st_mode) && st.st_size == 8890);
        f = fopen(path("/libctest.tmp"), "r");
        CHECK(f != NULL);
        if (f != NULL) {
                while (fgets(line, sizeof(line), f) != NULL)
                        n++;
                CHECK(n == 1000 && strcmp(line, "line 999\n") == 0);
                CHECK(fseek(f, 5, SEEK_SET) == 0 && fgetc(f) == '0');
                CHECK(ftell(f) == 6);
                CHECK(fstat(fileno(f), &st) == 0 && st.st_size == 8890);
                fclose(f);
        }
        f = fopen(path("/libctest.tmp"), "a");
        CHECK(f != NULL);
        if (f != NULL) {
                fputs("tail\n", f);
                fclose(f);
        }
        CHECK(stat(path("/libctest.tmp"), &st) == 0 && st.st_size == 8895);
        f = fopen(path("/libctest.tmp"), "r");
        CHECK(f != NULL);
        if (f != NULL) {
                fd = fileno(f);
                while (fgetc(f) != EOF)
                        ;
                CHECK(feof(f) && !ferror(f));
                CHECK(freopen(path("/libctest.tmp"), "r", f) == f);
                CHECK(!feof(f) && !ferror(f));
                CHECK(fileno(f) == fd);
                CHECK(read(fd, line, 4) == 4 && memcmp(line, "line", 4) == 0);
                CHECK(fclose(f) == 0);
        }
        f = fopen(path("/libctest.tmp"), "a");
        CHECK(f != NULL);
        if (f != NULL) {
                CHECK(fgetc(f) == EOF && ferror(f));
                CHECK(freopen(path("/libctest.tmp"), "r", f) == f);
                CHECK(!feof(f) && !ferror(f));
                CHECK(fgetc(f) == 'l');
                CHECK(fclose(f) == 0);
        }
        CHECK(rename(path("/libctest.tmp"), path("/libctest.mv")) == 0);
        CHECK(unlink(path("/libctest.mv")) == 0);
        CHECK(unlink(path("/libctest.mv")) == -1 && errno == ENOENT);
        CHECK(fopen(path("/no/such/file"), "r") == NULL && errno == ENOENT);
        CHECK(strerror(ENOENT) != NULL && strlen(strerror(ENOENT)) > 0);

        /* open() flags; O_CLOEXEC the library carries out itself. */
        fd = open(path("/bin"), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
        if (fd >= 0)
                close(fd);
        CHECK(open(path("/bin/hello"), O_RDONLY | O_DIRECTORY) == -1 &&
            errno == ENOTDIR);
        CHECK(mkdir("/", 0755) == -1 && errno == EEXIST);
        CHECK(mkdir(".", 0755) == -1 && errno == EEXIST);
        CHECK(mkdir(path("/libctest.d"), 0755) == 0);
        CHECK(mkdir(path("/libctest.d"), 0755) == -1 && errno == EEXIST);
        CHECK(rmdir(path("/libctest.d")) == 0);

        d = opendir(path("/bin"));
        CHECK(d != NULL);
        if (d != NULL) {
                n = 0;
                while ((de = readdir(d)) != NULL) {
                        n++;
                        if (strcmp(de->d_name, "libctest") == 0)
                                seen_self = 1;
                        if (strcmp(de->d_name, "hello") == 0)
                                seen_hello = 1;
                }
                CHECK(closedir(d) == 0);
                CHECK(seen_self && seen_hello && n >= 4);
        }
        d = opendir(path("/many"));
        CHECK(d != NULL);
        if (d != NULL) {
                n = 0;
                while ((de = readdir(d)) != NULL)
                        if (strncmp(de->d_name, "f", 1) == 0)
                                n++;
                closedir(d);
                CHECK(n == 200);
        }
}

/* fork, exit statuses, exec, and abort. */
static void
test_procs(void)
{
        int status = -1;
        pid_t pid, self = getpid();

        CHECK(self > 1 && getppid() >= 0);
        pid = fork();
        if (pid == 0) {
                if (getpid() == self || getppid() != self)
                        _exit(99);
                exit(7);
        }
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7);

        pid = fork();
        if (pid == 0) {
                abort();
                _exit(98);
        }
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);

        pid = fork();
        if (pid == 0) {
                char *argv[] = { "hello", NULL };
                char *envp[] = { NULL };

                execve(path("/bin/hello"), argv, envp);
                _exit(97);
        }
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

        CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
}

static volatile sig_atomic_t got_sig, got_code;
static jmp_buf jb;
static volatile uintptr_t bad_addr = 16;       /* unmapped; hidden from the compiler */

static void
on_usr1(int sig)
{
        got_sig = sig;
}

static void
on_info(int sig, siginfo_t *si, void *uc)
{
        (void)uc;
        got_sig = sig;
        got_code = si->si_code;
}

static void
on_segv(int sig)
{
        (void)sig;
        longjmp(jb, 1);
}

/* Handlers, masks, and resuming after a handler returns. */
static void
test_signals(void)
{
        struct sigaction sa;
        sigset_t set, old, pend;

        CHECK(signal(SIGUSR1, on_usr1) != SIG_ERR);
        got_sig = 0;
        CHECK(raise(SIGUSR1) == 0);
        CHECK(got_sig == SIGUSR1);

        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_info;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        CHECK(sigaction(SIGUSR2, &sa, NULL) == 0);
        got_sig = 0;
        got_code = 1;
        CHECK(kill(getpid(), SIGUSR2) == 0);
        CHECK(got_sig == SIGUSR2 && got_code == SI_USER);

        sigemptyset(&set);
        sigaddset(&set, SIGUSR1);
        CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);
        got_sig = 0;
        raise(SIGUSR1);
        CHECK(got_sig == 0);
        CHECK(sigpending(&pend) == 0 && sigismember(&pend, SIGUSR1) == 1);
        CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
        CHECK(got_sig == SIGUSR1);

        signal(SIGSEGV, on_segv);
        if (setjmp(jb) == 0) {
                *(volatile int *)bad_addr = 1;
                CHECK(!"no fault");
        }
        signal(SIGSEGV, SIG_DFL);
}

/* The clocks, uname, and errno, which lives at the thread pointer. */
static void
test_misc(void)
{
        struct timespec ts;
        struct timeval tv;
        struct utsname u;
        time_t t = time(NULL);

        CHECK(t > 1700000000);
        CHECK(clock_gettime(CLOCK_REALTIME, &ts) == 0);
        CHECK(ts.tv_sec >= t && ts.tv_nsec >= 0 && ts.tv_nsec < 1000000000);
        CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
        CHECK(gettimeofday(&tv, NULL) == 0 && tv.tv_sec >= t);
        CHECK(uname(&u) == 0 && strcmp(u.sysname, "Belka") == 0);
        errno = 0;
        CHECK(close(-1) == -1 && errno == EBADF);
        CHECK(&errno != NULL);
}

static long
mono_ms(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static long
cpu_ms(void)
{
        struct timespec ts;

        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
        return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Spin until this process has used ms more of processor time. */
static void
burn_cpu(long ms)
{
        long t0 = mono_ms(), c0 = cpu_ms();

        do {
                for (volatile int i = 0; i < 100000; i++)
                        continue;
        } while (cpu_ms() - c0 < ms && mono_ms() - t0 < 20000);
}

/*
 * Spend about ms of processor time in the kernel: copies out of
 * /dev/zero, a megabyte at a time.
 */
static void
burn_sys(long ms)
{
        static char buf[1 << 20];
        struct tms t0, t;
        long w0 = mono_ms();
        int fd = open("/dev/zero", O_RDONLY);

        if (fd < 0)
                return;
        times(&t0);
        do {
                if (read(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf))
                        break;
                times(&t);
        } while ((t.tms_stime - t0.tms_stime) * 10 < ms &&
            mono_ms() - w0 < 20000);
        close(fd);
}

static long
tv_ticks(const struct timeval *tv)
{
        return tv->tv_sec * 100 + tv->tv_usec / 10000;
}

/*
 * User and system time apart: spinning counts as user time, copying in
 * the kernel as system time, for this process (times, getrusage), for a
 * reaped child (times, getrusage), and for the child wait4 returns.
 */
static void
test_cpu_split(void)
{
        struct tms t0, t1, t2;
        struct rusage ru;
        int status;
        pid_t pid;

        times(&t0);
        burn_cpu(200);
        times(&t1);
        burn_sys(200);
        times(&t2);
        if (t1.tms_utime - t0.tms_utime < 16 ||
            (t1.tms_stime - t0.tms_stime) * 4 > t1.tms_utime - t0.tms_utime ||
            t2.tms_stime - t1.tms_stime < 16 ||
            (t2.tms_utime - t1.tms_utime) * 4 > t2.tms_stime - t1.tms_stime)
                printf("libctest: cpu split: user %ld+%ld system %ld+%ld\n",
                    (long)(t1.tms_utime - t0.tms_utime),
                    (long)(t2.tms_utime - t1.tms_utime),
                    (long)(t1.tms_stime - t0.tms_stime),
                    (long)(t2.tms_stime - t1.tms_stime));
        CHECK(t1.tms_utime - t0.tms_utime >= 16);
        CHECK((t1.tms_stime - t0.tms_stime) * 4 <=
            t1.tms_utime - t0.tms_utime);
        CHECK(t2.tms_stime - t1.tms_stime >= 16);
        CHECK((t2.tms_utime - t1.tms_utime) * 4 <=
            t2.tms_stime - t1.tms_stime);

        /* getrusage agrees with times, give or take the ticks since. */
        CHECK(getrusage(RUSAGE_SELF, &ru) == 0);
        CHECK(tv_ticks(&ru.ru_utime) >= (long)t2.tms_utime &&
            tv_ticks(&ru.ru_utime) - (long)t2.tms_utime < 50);
        CHECK(tv_ticks(&ru.ru_stime) >= (long)t2.tms_stime &&
            tv_ticks(&ru.ru_stime) - (long)t2.tms_stime < 50);

        /* A child's: wait4 reports its own, times its parent's total. */
        times(&t0);
        pid = fork();
        if (pid == 0) {
                burn_cpu(100);
                burn_sys(200);
                _exit(0);
        }
        memset(&ru, 0, sizeof(ru));
        CHECK(pid > 0 && wait4(pid, &status, 0, &ru) == pid &&
            WIFEXITED(status));
        times(&t1);
        if (tv_ticks(&ru.ru_utime) < 8 || tv_ticks(&ru.ru_stime) < 16)
                printf("libctest: cpu split: child user %ld system %ld\n",
                    tv_ticks(&ru.ru_utime), tv_ticks(&ru.ru_stime));
        CHECK(tv_ticks(&ru.ru_utime) >= 8 && tv_ticks(&ru.ru_stime) >= 16);
        CHECK(tv_ticks(&ru.ru_utime) < tv_ticks(&ru.ru_stime));
        CHECK(t1.tms_cutime - t0.tms_cutime == tv_ticks(&ru.ru_utime));
        CHECK(t1.tms_cstime - t0.tms_cstime == tv_ticks(&ru.ru_stime));
        CHECK(getrusage(RUSAGE_CHILDREN, &ru) == 0 &&
            tv_ticks(&ru.ru_utime) == (long)t1.tms_cutime &&
            tv_ticks(&ru.ru_stime) == (long)t1.tms_cstime);
}

/* The clocks, sleeping, processor time, and sched_yield(). */
static void
test_clocks(void)
{
        struct timespec res, a, b, req = { 0, 30000000 };
        struct timeval tv;
        struct tms t0, t1;
        clock_t e0, e1, c0;
        int ok = 1, status = -1;
        pid_t pid;
        long t;

        /* 1 ns from an invariant TSC, else a clock tick. */
        CHECK(clock_getres(CLOCK_MONOTONIC, &res) == 0);
        CHECK(res.tv_sec == 0 &&
            (res.tv_nsec == 1 || res.tv_nsec == 10000000));
        /* At 1 ns, reads a few microseconds apart differ. */
        if (res.tv_nsec == 1) {
                int distinct = 0;

                clock_gettime(CLOCK_MONOTONIC, &a);
                for (int i = 0; i < 1000; i++) {
                        clock_gettime(CLOCK_MONOTONIC, &b);
                        if (b.tv_nsec != a.tv_nsec || b.tv_sec != a.tv_sec)
                                distinct++;
                        a = b;
                }
                CHECK(distinct > 100);
        }
        CHECK(clock_getres(CLOCK_PROCESS_CPUTIME_ID, &res) == 0 &&
            res.tv_sec == 0 && res.tv_nsec == 10000000);
        CHECK(clock_gettime(99, &a) == -1 && errno == EINVAL);

        /* Monotonic: never earlier than the read before. */
        clock_gettime(CLOCK_MONOTONIC, &a);
        for (int i = 0; i < 10000; i++) {
                clock_gettime(CLOCK_MONOTONIC, &b);
                if (b.tv_sec < a.tv_sec ||
                    (b.tv_sec == a.tv_sec && b.tv_nsec < a.tv_nsec))
                        ok = 0;
                a = b;
        }
        CHECK(ok);
        CHECK(clock_gettime(CLOCK_BOOTTIME, &b) == 0 && b.tv_sec >= a.tv_sec);

        /* The time of day agrees with gettimeofday(). */
        CHECK(clock_gettime(CLOCK_REALTIME, &a) == 0 &&
            gettimeofday(&tv, NULL) == 0);
        CHECK(tv.tv_sec - a.tv_sec <= 1 && tv.tv_sec >= a.tv_sec);

        t = mono_ms();
        CHECK(nanosleep(&req, NULL) == 0);
        t = mono_ms() - t;
        CHECK(t >= 30 && t < 2000);

        /* Processor time: this process's, an LWP's, and a child's. */
        e0 = times(&t0);
        c0 = clock();
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &a);
        burn_cpu(100);
        e1 = times(&t1);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &b);
        CHECK(e0 != (clock_t)-1 && e1 >= e0);
        CHECK(t1.tms_utime - t0.tms_utime >= 8);
        CHECK(clock() - c0 >= 80000);
        CHECK(b.tv_sec * 1000 + b.tv_nsec / 1000000 -
            (a.tv_sec * 1000 + a.tv_nsec / 1000000) >= 80);
        CHECK(sysconf(_SC_CLK_TCK) == 100);
        CHECK(_POSIX_ASYNCHRONOUS_IO == -1 && _POSIX_REALTIME_SIGNALS >= 200112L);
        errno = 0;
        CHECK(sysconf(_SC_ASYNCHRONOUS_IO) == -1 && errno == 0);
        CHECK(sysconf(_SC_REALTIME_SIGNALS) >= 200112L && errno == 0);
        /* Vim sizes its signal stack so. */
        CHECK(sysconf(_SC_SIGSTKSZ) == SIGSTKSZ && errno == 0);
        CHECK(sysconf(_SC_MINSIGSTKSZ) == MINSIGSTKSZ && errno == 0);

        pid = fork();
        if (pid == 0) {
                burn_cpu(100);
                _exit(0);
        }
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid);
        times(&t1);
        CHECK(t1.tms_cutime - t0.tms_cutime >= 8);

        CHECK(sched_yield() == 0);
        test_cpu_split();
}

static volatile int got_sigpipe;

static void
on_sigpipe(int sig)
{
        (void)sig;
        got_sigpipe++;
}

/* Read exactly n bytes, or fewer at end of file. */
static ssize_t
read_full(int fd, void *buf, size_t n)
{
        size_t done = 0;

        while (done < n) {
                ssize_t r = read(fd, (char *)buf + done, n - done);

                if (r <= 0)
                        return r < 0 ? r : (ssize_t)done;
                done += (size_t)r;
        }
        return (ssize_t)done;
}

/* Pipes: data, end of file, EPIPE, non-blocking ends, and atomic writes. */
static volatile sig_atomic_t pipe_flow_timeout;

static void
on_pipe_flow_alarm(int signal_number)
{
        (void)signal_number;
        pipe_flow_timeout = 1;
}

/* Repeated large writes race readers draining a full pipe on another CPU. */
static void
test_pipe_flow(void)
{
        static unsigned char block[65536];
        unsigned char buffer[4096];
        struct sigaction action = { 0 }, previous;
        int fd[2], status, valid = 1;
        pid_t child;
        ssize_t n = -1;
        size_t total = 0;

        if (pipe(fd) != 0) {
                CHECK(0);
                return;
        }
        child = fork();
        if (child == 0) {
                close(fd[0]);
                for (size_t i = 0; i < sizeof(block); i++)
                        block[i] = (unsigned char)(i * 13 + 7);
                for (int i = 0; i < 64; i++) {
                        if (write(fd[1], block, sizeof(block)) != (ssize_t)sizeof(block))
                                _exit(1);
                }
                _exit(0);
        }
        close(fd[1]);
        if (child < 0) {
                CHECK(0);
                close(fd[0]);
                return;
        }
        action.sa_handler = on_pipe_flow_alarm;
        sigemptyset(&action.sa_mask);
        CHECK(sigaction(SIGALRM, &action, &previous) == 0);
        pipe_flow_timeout = 0;
        alarm(10);
        while (!pipe_flow_timeout) {
                n = read(fd[0], buffer, sizeof(buffer));
                if (n <= 0)
                        break;
                for (ssize_t i = 0; i < n; i++) {
                        if (buffer[i] != (unsigned char)((total + i) * 13 + 7))
                                valid = 0;
                }
                total += (size_t)n;
        }
        alarm(0);
        CHECK(sigaction(SIGALRM, &previous, NULL) == 0);
        CHECK(!pipe_flow_timeout && valid && n == 0 && total == 64 * sizeof(block));
        close(fd[0]);
        if (pipe_flow_timeout || n != 0)
                kill(child, SIGKILL);
        CHECK(waitpid(child, &status, 0) == child &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void
test_pipes(void)
{
        static char big[100000], rec[PIPE_BUF];
        char buf[64];
        struct stat st;
        struct iovec iov[3];
        int fds[2], status = -1, ok, flags;
        ssize_t n, total;
        pid_t pid, kids[2];

        CHECK(pipe(fds) == 0);
        CHECK(write(fds[1], "hello", 5) == 5);
        CHECK(read(fds[0], buf, sizeof(buf)) == 5 &&
            memcmp(buf, "hello", 5) == 0);
        CHECK(fstat(fds[0], &st) == 0 && S_ISFIFO(st.st_mode));
        CHECK(lseek(fds[0], 0, SEEK_SET) == -1 && errno == ESPIPE);
        CHECK(pread(fds[0], buf, 1, 0) == -1 && errno == ESPIPE);
        CHECK(write(fds[0], "x", 1) == -1 && errno == EBADF);

        /* Vectored I/O through it. */
        iov[0].iov_base = "ab";
        iov[0].iov_len = 2;
        iov[1].iov_base = "cde";
        iov[1].iov_len = 3;
        iov[2].iov_base = "f";
        iov[2].iov_len = 1;
        CHECK(writev(fds[1], iov, 3) == 6);
        memset(buf, 0, sizeof(buf));
        iov[0].iov_base = buf;
        iov[0].iov_len = 4;
        iov[1].iov_base = buf + 10;
        iov[1].iov_len = 10;
        CHECK(readv(fds[0], iov, 2) == 6);
        CHECK(memcmp(buf, "abcd", 4) == 0 && memcmp(buf + 10, "ef", 2) == 0);
        CHECK(fsync(fds[0]) == -1 && errno == EINVAL);

        CHECK(close(fds[1]) == 0);
        CHECK(read(fds[0], buf, sizeof(buf)) == 0);
        close(fds[0]);

        /* No reader: SIGPIPE, then EPIPE. */
        CHECK(signal(SIGPIPE, on_sigpipe) != SIG_ERR);
        CHECK(pipe(fds) == 0);
        close(fds[0]);
        got_sigpipe = 0;
        CHECK(write(fds[1], "x", 1) == -1 && errno == EPIPE);
        CHECK(got_sigpipe == 1);
        close(fds[1]);
        signal(SIGPIPE, SIG_DFL);

        /* Non-blocking: EAGAIN on an empty pipe and on a full one. */
        CHECK(pipe(fds) == 0);
        flags = fcntl(fds[0], F_GETFL);
        CHECK(fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) == 0);
        flags = fcntl(fds[1], F_GETFL);
        CHECK(fcntl(fds[1], F_SETFL, flags | O_NONBLOCK) == 0);
        CHECK(read(fds[0], buf, 1) == -1 && errno == EAGAIN);
        memset(rec, 'r', sizeof(rec));
        total = 0;
        while ((n = write(fds[1], rec, sizeof(rec))) > 0)
                total += n;
        CHECK(n == -1 && errno == EAGAIN);
        CHECK(total >= PIPE_BUF && total % PIPE_BUF == 0);
        close(fds[0]);
        close(fds[1]);

        /* More than a pipe holds, from a child, read back in order. */
        for (size_t i = 0; i < sizeof(big); i++)
                big[i] = (char)(i * 13 + 7);
        CHECK(pipe(fds) == 0);
        pid = fork();
        if (pid == 0) {
                close(fds[0]);
                _exit(write(fds[1], big, sizeof(big)) == (ssize_t)sizeof(big) ?
                    0 : 1);
        }
        close(fds[1]);
        ok = 1;
        total = 0;
        for (;;) {
                n = read(fds[0], rec, sizeof(rec));
                if (n <= 0)
                        break;
                if (total + n > (ssize_t)sizeof(big) ||
                    memcmp(rec, big + total, (size_t)n) != 0)
                        ok = 0;
                total += n;
        }
        CHECK(ok && n == 0 && total == (ssize_t)sizeof(big));
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
        close(fds[0]);

        /* Two writers of PIPE_BUF records: no record is interleaved. */
        CHECK(pipe(fds) == 0);
        for (int k = 0; k < 2; k++) {
                kids[k] = fork();
                if (kids[k] == 0) {
                        close(fds[0]);
                        memset(rec, 'A' + k, sizeof(rec));
                        for (int i = 0; i < 100; i++) {
                                if (write(fds[1], rec, sizeof(rec)) !=
                                    (ssize_t)sizeof(rec))
                                        _exit(1);
                        }
                        _exit(0);
                }
        }
        close(fds[1]);
        ok = 1;
        total = 0;
        while ((n = read_full(fds[0], rec, sizeof(rec))) == (ssize_t)sizeof(rec)) {
                for (size_t i = 1; i < sizeof(rec); i++) {
                        if (rec[i] != rec[0])
                                ok = 0;
                }
                total++;
        }
        CHECK(ok && n == 0 && total == 200);
        for (int k = 0; k < 2; k++)
                CHECK(kids[k] > 0 && waitpid(kids[k], &status, 0) == kids[k] &&
                    WIFEXITED(status) && WEXITSTATUS(status) == 0);
        close(fds[0]);
}

/*
 * A named FIFO at name: making it, its attributes, the non-blocking
 * opens, the rendezvous of a blocking reader and writer either way
 * round, end of file, and its data going once both ends are closed.
 */
static void
test_fifo_at(const char *name)
{
        struct stat st, fst;
        char buf[8];
        int rfd, wfd, fd, status;
        pid_t kid;

        CHECK(mkfifo(name, 0640) == 0);
        CHECK(mkfifo(name, 0640) == -1 && errno == EEXIST);
        CHECK(stat(name, &st) == 0 && S_ISFIFO(st.st_mode) &&
            (st.st_mode & 07777) == 0640 && st.st_size == 0);

        /* No reader: a non-blocking writer fails; a reader goes ahead. */
        CHECK(open(name, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
        rfd = open(name, O_RDONLY | O_NONBLOCK);
        CHECK(rfd >= 0);
        CHECK(read(rfd, buf, sizeof(buf)) == 0);        /* no writer: EOF */
        wfd = open(name, O_WRONLY | O_NONBLOCK);
        CHECK(wfd >= 0);
        CHECK(fstat(wfd, &fst) == 0 && S_ISFIFO(fst.st_mode) &&
            fst.st_ino == st.st_ino && fst.st_dev == st.st_dev);
        CHECK(lseek(wfd, 0, SEEK_SET) == -1 && errno == ESPIPE);
        CHECK(write(wfd, "hello", 5) == 5);
        CHECK(read(rfd, buf, sizeof(buf)) == 5 && memcmp(buf, "hello", 5) == 0);
        CHECK(read(rfd, buf, sizeof(buf)) == -1 && errno == EAGAIN);
        close(wfd);
        CHECK(read(rfd, buf, sizeof(buf)) == 0);
        close(rfd);

        /* A blocking writer waits for the reader. */
        kid = fork();
        if (kid == 0) {
                fd = open(name, O_WRONLY);
                _exit(fd >= 0 && write(fd, "ping", 4) == 4 ? 0 : 1);
        }
        usleep(50000);
        rfd = open(name, O_RDONLY);
        CHECK(rfd >= 0);
        CHECK(read_full(rfd, buf, 4) == 4 && memcmp(buf, "ping", 4) == 0);
        CHECK(read(rfd, buf, sizeof(buf)) == 0);
        close(rfd);
        CHECK(kid > 0 && waitpid(kid, &status, 0) == kid &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);

        /* A blocking reader waits for the writer. */
        kid = fork();
        if (kid == 0) {
                fd = open(name, O_RDONLY);
                _exit(fd >= 0 && read_full(fd, buf, 4) == 4 &&
                    memcmp(buf, "pong", 4) == 0 ? 0 : 1);
        }
        usleep(50000);
        wfd = open(name, O_WRONLY);
        CHECK(wfd >= 0);
        CHECK(write(wfd, "pong", 4) == 4);
        close(wfd);
        CHECK(kid > 0 && waitpid(kid, &status, 0) == kid &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);

        /* Opened for both, it never waits; closing both ends drops data. */
        fd = open(name, O_RDWR);
        CHECK(fd >= 0);
        CHECK(write(fd, "x", 1) == 1);
        close(fd);
        fd = open(name, O_RDWR | O_NONBLOCK);
        CHECK(fd >= 0);
        CHECK(read(fd, buf, sizeof(buf)) == -1 && errno == EAGAIN);
        close(fd);

        CHECK(unlink(name) == 0);
        CHECK(stat(name, &st) == -1 && errno == ENOENT);
}

static long
ms_since(const struct timespec *t0)
{
        struct timespec t;

        clock_gettime(CLOCK_MONOTONIC, &t);
        return (t.tv_sec - t0->tv_sec) * 1000 +
            (t.tv_nsec - t0->tv_nsec) / 1000000;
}

/*
 * poll() and select(): the events of pipe ends and files, hang-up and
 * error, bad descriptors, the timeout, a wakeup by another process, and
 * a signal ending the wait.
 */
static void
test_poll(void)
{
        struct pollfd pfd[3];
        struct sigaction sa, old;
        struct timespec t0;
        struct timeval tv;
        fd_set rset, wset;
        int fds[2], fd, status;
        char c;
        pid_t kid;

        CHECK(pipe(fds) == 0);
        pfd[0] = (struct pollfd){ fds[0], POLLIN, 0 };
        pfd[1] = (struct pollfd){ fds[1], POLLOUT | POLLIN, 0 };
        pfd[2] = (struct pollfd){ -1, POLLIN, 0 };     /* ignored */
        CHECK(poll(pfd, 3, 0) == 1 && pfd[0].revents == 0 &&
            pfd[1].revents == POLLOUT && pfd[2].revents == 0);
        CHECK(write(fds[1], "x", 1) == 1);
        CHECK(poll(pfd, 1, 0) == 1 && pfd[0].revents == POLLIN);

        /* The timeout, with nothing to read. */
        CHECK(read(fds[0], &c, 1) == 1);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(poll(pfd, 1, 100) == 0 && pfd[0].revents == 0);
        CHECK(ms_since(&t0) >= 100);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(poll(NULL, 0, 30) == 0 && ms_since(&t0) >= 30);

        /* select() on the same pipe. */
        FD_ZERO(&rset);
        FD_ZERO(&wset);
        FD_SET(fds[0], &rset);
        FD_SET(fds[1], &wset);
        tv = (struct timeval){ 0, 0 };
        CHECK(select(fds[1] + 1, &rset, &wset, NULL, &tv) == 1 &&
            !FD_ISSET(fds[0], &rset) && FD_ISSET(fds[1], &wset));

        /* Another process writes while we wait without a timeout. */
        kid = fork();
        if (kid == 0) {
                usleep(50000);
                _exit(write(fds[1], "y", 1) == 1 ? 0 : 1);
        }
        CHECK(poll(pfd, 1, -1) == 1 && pfd[0].revents == POLLIN);
        CHECK(kid > 0 && waitpid(kid, &status, 0) == kid &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
        FD_ZERO(&rset);
        FD_SET(fds[0], &rset);
        CHECK(select(fds[0] + 1, &rset, NULL, NULL, NULL) == 1 &&
            FD_ISSET(fds[0], &rset));
        CHECK(read(fds[0], &c, 1) == 1 && c == 'y');

        /* A signal ends the wait with EINTR, SA_RESTART or not. */
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_usr1;
        sa.sa_flags = SA_RESTART;
        CHECK(sigaction(SIGUSR1, &sa, &old) == 0);
        got_sig = 0;
        kid = fork();
        if (kid == 0) {
                usleep(50000);
                kill(getppid(), SIGUSR1);
                _exit(0);
        }
        CHECK(poll(pfd, 1, 5000) == -1 && errno == EINTR &&
            got_sig == SIGUSR1);
        CHECK(kid > 0 && waitpid(kid, &status, 0) == kid);
        CHECK(sigaction(SIGUSR1, &old, NULL) == 0);

        /* No writer left: hang-up; no reader left: an error. */
        close(fds[1]);
        CHECK(poll(pfd, 1, 0) == 1 && pfd[0].revents == POLLHUP);
        CHECK(pipe(fds) == 0);
        close(fds[0]);
        pfd[0] = (struct pollfd){ fds[1], POLLOUT, 0 };
        CHECK(poll(pfd, 1, 0) == 1 && (pfd[0].revents & POLLERR) != 0);
        close(fds[1]);

        /* A closed descriptor, and a regular file (always ready). */
        pfd[0] = (struct pollfd){ fds[1], POLLIN, 0 };
        CHECK(poll(pfd, 1, 0) == 1 && pfd[0].revents == POLLNVAL);
        fd = open(path("/libctest.poll"), O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        pfd[0] = (struct pollfd){ fd, POLLIN | POLLOUT, 0 };
        CHECK(poll(pfd, 1, -1) == 1 &&
            pfd[0].revents == (POLLIN | POLLOUT));
        close(fd);
        CHECK(unlink(path("/libctest.poll")) == 0);
}

/* Whether sig is in the calling thread's mask. */
static int
masked(int sig)
{
        sigset_t cur;

        return sigprocmask(SIG_BLOCK, NULL, &cur) == 0 &&
            sigismember(&cur, sig) == 1;
}

/*
 * ppoll() and pselect(): a timespec timeout, and a signal mask held
 * for the wait alone. A SIGUSR1 held and already pending ends a wait
 * whose mask lets it in, and is held again once the handler is done; a
 * wait that ends with an event puts the old mask back too.
 */
static void
test_ppoll(void)
{
        struct timespec t0, ts;
        struct pollfd pfd;
        struct sigaction sa, old;
        sigset_t usr1, usr2, none, pend;
        fd_set rset;
        int fds[2];
        char c;

        CHECK(pipe(fds) == 0);
        pfd = (struct pollfd){ fds[0], POLLIN, 0 };
        sigemptyset(&none);
        sigemptyset(&usr1);
        sigaddset(&usr1, SIGUSR1);
        sigemptyset(&usr2);
        sigaddset(&usr2, SIGUSR2);
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_usr1;
        CHECK(sigaction(SIGUSR1, &sa, &old) == 0);
        CHECK(sigprocmask(SIG_BLOCK, &usr1, NULL) == 0);

        /* The timeout, with no mask. */
        ts = (struct timespec){ 0, 50000000 };
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(ppoll(&pfd, 1, &ts, NULL) == 0 && ms_since(&t0) >= 50);
        ts = (struct timespec){ 0, 1000000000 };
        CHECK(ppoll(&pfd, 1, &ts, NULL) == -1 && errno == EINVAL);

        /* The pending signal gets in only through the wait's mask. */
        got_sig = 0;
        CHECK(kill(getpid(), SIGUSR1) == 0 && got_sig == 0);
        ts = (struct timespec){ 0, 0 };
        CHECK(ppoll(&pfd, 1, &ts, &usr2) == 0 && got_sig == 0);
        CHECK(masked(SIGUSR1) && !masked(SIGUSR2));
        ts = (struct timespec){ 5, 0 };
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(ppoll(&pfd, 1, &ts, &none) == -1 && errno == EINTR &&
            got_sig == SIGUSR1 && ms_since(&t0) < 5000);
        CHECK(masked(SIGUSR1));
        CHECK(sigpending(&pend) == 0 && sigismember(&pend, SIGUSR1) == 0);

        /* An event ends the wait, and the old mask comes back. */
        CHECK(write(fds[1], "z", 1) == 1);
        CHECK(ppoll(&pfd, 1, NULL, &usr2) == 1 && pfd.revents == POLLIN);
        CHECK(masked(SIGUSR1) && !masked(SIGUSR2));

        /* pselect(): the same with descriptor sets. */
        FD_ZERO(&rset);
        FD_SET(fds[0], &rset);
        CHECK(pselect(fds[0] + 1, &rset, NULL, NULL, NULL, &usr2) == 1 &&
            FD_ISSET(fds[0], &rset));
        CHECK(read(fds[0], &c, 1) == 1 && c == 'z');
        got_sig = 0;
        CHECK(kill(getpid(), SIGUSR1) == 0 && got_sig == 0);
        FD_ZERO(&rset);
        FD_SET(fds[0], &rset);
        ts = (struct timespec){ 5, 0 };
        CHECK(pselect(fds[0] + 1, &rset, NULL, NULL, &ts, &none) == -1 &&
            errno == EINTR && got_sig == SIGUSR1);
        CHECK(masked(SIGUSR1) && !masked(SIGUSR2));
        ts = (struct timespec){ 0, 30000000 };
        FD_ZERO(&rset);
        FD_SET(fds[0], &rset);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        CHECK(pselect(fds[0] + 1, &rset, NULL, NULL, &ts, NULL) == 0 &&
            ms_since(&t0) >= 30);

        CHECK(sigprocmask(SIG_UNBLOCK, &usr1, NULL) == 0);
        CHECK(sigaction(SIGUSR1, &old, NULL) == 0);
        close(fds[0]);
        close(fds[1]);
}

/* Run fn in a child; its wait status. */
static int
in_child(int (*fn)(void))
{
        int status = -1;
        pid_t kid = fork();

        if (kid == 0)
                _exit(fn());
        if (kid < 0)
                return -1;
        while (waitpid(kid, &status, 0) != kid)
                if (errno != EINTR)
                        return -1;
        return status;
}

static int
child_nofile(void)
{
        struct rlimit rl = { 8, 8 };
        int fd, last = -1;

        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
                return 1;
        while ((fd = dup(0)) >= 0)
                last = fd;
        if (errno != EMFILE || last != 7)
                return 2;
        if (dup2(0, 8) != -1 || errno != EBADF)
                return 3;
        if (fcntl(0, F_DUPFD, 8) != -1 || errno != EINVAL)
                return 4;
        return 0;
}

static int
child_fsize(void)
{
        struct rlimit rl = { 10, RLIM_INFINITY };
        int fd = open(path("/libctest.fsize"), O_RDWR | O_CREAT | O_TRUNC,
            0644);

        if (fd < 0 || signal(SIGXFSZ, SIG_IGN) == SIG_ERR ||
            setrlimit(RLIMIT_FSIZE, &rl) != 0)
                return 1;
        if (write(fd, "0123456789abcdefghij", 20) != 10)
                return 2;
        if (write(fd, "x", 1) != -1 || errno != EFBIG)
                return 3;
        if (ftruncate(fd, 100) != -1 || errno != EFBIG)
                return 4;
        if (ftruncate(fd, 5) != 0)
                return 5;
        signal(SIGXFSZ, SIG_DFL);
        (void)pwrite(fd, "y", 1, 10);   /* SIGXFSZ ends the process */
        return 6;
}

static int
child_vmem(void)
{
        struct rlimit rl = { 64UL << 20, RLIM_INFINITY };
        void *p;

        if (setrlimit(RLIMIT_AS, &rl) != 0)
                return 1;
        if (mmap(NULL, 256UL << 20, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED ||
            errno != ENOMEM)
                return 2;
        p = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return p == MAP_FAILED ? 3 : 0;
}

static volatile sig_atomic_t got_xcpu;

static void
on_xcpu(int sig)
{
        (void)sig;
        got_xcpu = 1;
}

/* The CPU-limit child waited too long: say how long, by both clocks. */
static int
cpu_gave_up(int code, const struct timespec *t0)
{
        struct tms tms;

        times(&tms);
        printf("libctest: cpu limit child: gave up (%d) after %ld ms, "
            "%ld ticks of processor time\n", code, ms_since(t0),
            (long)tms.tms_utime);
        fflush(stdout);         /* the child leaves with _exit */
        return code;
}

/* Spin past one second of processor time (SIGXCPU) and two (SIGKILL). */
static int
child_cpu(void)
{
        struct rlimit rl = { 1, 2 };
        struct timespec t0;

        if (signal(SIGXCPU, on_xcpu) == SIG_ERR ||
            setrlimit(RLIMIT_CPU, &rl) != 0)
                return 1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        while (!got_xcpu)
                if (ms_since(&t0) > 60000)
                        return cpu_gave_up(2, &t0);
        for (;;)
                if (ms_since(&t0) > 120000)
                        return cpu_gave_up(3, &t0);
}

/* getrlimit and setrlimit, and each limit enforced. */
static void
test_rlimits(void)
{
        struct rlimit rl;
        int status;

        CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur == 1024 &&
            rl.rlim_max == 1024);
        CHECK(getrlimit(RLIMIT_STACK, &rl) == 0 &&
            rl.rlim_cur == 8UL << 20 && rl.rlim_max == RLIM_INFINITY);
        CHECK(getrlimit(RLIMIT_CPU, &rl) == 0 &&
            rl.rlim_cur == RLIM_INFINITY);
        CHECK(getrlimit(99, &rl) == -1 && errno == EINVAL);
        rl = (struct rlimit){ 2, 1 };
        CHECK(setrlimit(RLIMIT_CORE, &rl) == -1 && errno == EINVAL);

        status = in_child(child_nofile);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        status = in_child(child_fsize);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGXFSZ);
        CHECK(unlink(path("/libctest.fsize")) == 0);
        status = in_child(child_vmem);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        status = in_child(child_cpu);
        if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL)
                printf("libctest: cpu limit child: status %#x\n", status);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

        /* getrusage: the CPU child's two seconds, and our own time. */
        {
                struct rusage ru;
                struct tms tms;
                long ticks;

                CHECK(getrusage(RUSAGE_CHILDREN, &ru) == 0 &&
                    tv_ticks(&ru.ru_utime) + tv_ticks(&ru.ru_stime) >= 200 &&
                    ru.ru_utime.tv_usec >= 0 && ru.ru_utime.tv_usec < 1000000 &&
                    ru.ru_stime.tv_usec >= 0 && ru.ru_stime.tv_usec < 1000000);
                times(&tms);
                CHECK(getrusage(RUSAGE_SELF, &ru) == 0);
                ticks = ru.ru_utime.tv_sec * 100 + ru.ru_utime.tv_usec / 10000;
                CHECK(ticks >= (long)tms.tms_utime);
                CHECK(getrusage(5, &ru) == -1 && errno == EINVAL);
        }
}

/* Named FIFOs on ext2 (dir) and on tmpfs (the root). */
static void
test_fifos(void)
{
        test_fifo_at(path("/libctest.fifo"));
        test_fifo_at("/libctest.fifo");
}

/* fsync(), and the modes and owners of files. */
static void
test_file_ops(void)
{
        struct stat st;
        int fd;

        fd = open(path("/libctest.mode"), O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(write(fd, "data", 4) == 4);
        CHECK(fsync(fd) == 0);
        CHECK(fchmod(fd, 0600) == 0);
        CHECK(fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0600);
        CHECK(chmod(path("/libctest.mode"), 0640) == 0);
        CHECK(stat(path("/libctest.mode"), &st) == 0 &&
            (st.st_mode & 07777) == 0640);

        /* Owners: -1 keeps an id; ids past 16 bits; lchown on the link. */
        CHECK(chown(path("/libctest.mode"), 100, 200) == 0);
        CHECK(stat(path("/libctest.mode"), &st) == 0 && st.st_uid == 100 &&
            st.st_gid == 200);
        CHECK(chown(path("/libctest.mode"), (uid_t)-1, 70000) == 0);
        CHECK(stat(path("/libctest.mode"), &st) == 0 && st.st_uid == 100 &&
            st.st_gid == 70000);
        CHECK(fchown(fd, 70001, (gid_t)-1) == 0);
        CHECK(fstat(fd, &st) == 0 && st.st_uid == 70001 &&
            st.st_gid == 70000);
        CHECK(symlink("libctest.mode", path("/libctest.link")) == 0);
        CHECK(lchown(path("/libctest.link"), 5, 6) == 0);
        CHECK(lstat(path("/libctest.link"), &st) == 0 && st.st_uid == 5 &&
            st.st_gid == 6);
        CHECK(stat(path("/libctest.link"), &st) == 0 && st.st_uid == 70001);
        CHECK(chown(path("/libctest.link"), 0, 0) == 0);
        CHECK(stat(path("/libctest.mode"), &st) == 0 && st.st_uid == 0 &&
            st.st_gid == 0);
        CHECK(lstat(path("/libctest.link"), &st) == 0 && st.st_uid == 5);
        CHECK(unlink(path("/libctest.link")) == 0);
        CHECK(chown(path("/libctest.none"), 0, 0) == -1 && errno == ENOENT);
        close(fd);
        CHECK(unlink(path("/libctest.mode")) == 0);
}

/* getopt over words; the letters it returns, '?' and ':' as they come. */
static void
run_getopt(int argc, char **argv, const char *opts, char *out, size_t len)
{
        size_t n = 0;
        int c;

        optind = 1;
        opterr = 0;
        while (n + 3 < len) {
                optarg = NULL;          /* set only for an option with one */
                if ((c = getopt(argc, argv, opts)) == -1)
                        break;
                out[n++] = (char)c;
                if (c != '?' && c != ':' && optarg != NULL) {
                        out[n++] = '=';
                        n += (size_t)snprintf(out + n, len - n, "%s,", optarg);
                }
        }
        out[n] = '\0';
}

/*
 * getopt as POSIX has it: clusters, an argument in the same word or the
 * next (even one beginning with '-'), an unknown letter in a cluster, a
 * missing argument, and the stop at the first operand without moving
 * later options before it.
 */
static void
test_getopt(void)
{
        char out[128];
        char *a1[] = { "p", "-cv", "-e", "x", "f", NULL };
        char *a2[] = { "p", "-cefoo", "-e", "-v", NULL };
        char *a3[] = { "p", "-czv", NULL };
        char *a4[] = { "p", "-v", "-e", NULL };
        char *a5[] = { "p", "-c", "file", "-v", NULL };
        char *a6[] = { "p", "-c", "--", "-v", NULL };

        run_getopt(5, a1, "cve:", out, sizeof(out));
        CHECK(strcmp(out, "cve=x,") == 0 && optind == 4);
        run_getopt(4, a2, "cve:", out, sizeof(out));
        CHECK(strcmp(out, "ce=foo,e=-v,") == 0 && optind == 4);
        run_getopt(2, a3, "cv", out, sizeof(out));
        CHECK(strcmp(out, "c?v") == 0 && optopt == 'z');
        run_getopt(3, a4, ":ve:", out, sizeof(out));
        CHECK(strcmp(out, "v:") == 0 && optopt == 'e');
        run_getopt(4, a5, "cv", out, sizeof(out));
        CHECK(strcmp(out, "c") == 0 && optind == 2 &&
            strcmp(a5[2], "file") == 0 && strcmp(a5[3], "-v") == 0);
        run_getopt(4, a6, "cv", out, sizeof(out));
        CHECK(strcmp(out, "c") == 0 && optind == 3);
}

/* mktime brings fields back into range and fills in the day of the week. */
static void
test_mktime(void)
{
        struct tm tm;

        memset(&tm, 0, sizeof(tm));
        tm.tm_year = 2001 - 1900;
        tm.tm_mon = 12;                 /* the 13th month: January 2002 */
        tm.tm_mday = 32;                /* and the 32nd: February 1 */
        tm.tm_hour = 25;                /* an hour into February 2 */
        CHECK(timegm(&tm) == 1012611600);
        CHECK(tm.tm_year == 102 && tm.tm_mon == 1 && tm.tm_mday == 2 &&
            tm.tm_hour == 1 && tm.tm_wday == 6 && tm.tm_yday == 32);
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = 2000 - 1900;
        tm.tm_mon = -1;                 /* December 1999 */
        tm.tm_mday = 31;
        CHECK(mktime(&tm) != (time_t)-1 && tm.tm_year == 99 &&
            tm.tm_mon == 11 && tm.tm_mday == 31);
}

/* fcntl(fd, cmd) on the range given; for F_GETLK, *out gets the answer. */
static int
lk(int fd, int cmd, int type, int whence, off_t start, off_t len,
    struct flock *out)
{
        struct flock fl;
        int r;

        memset(&fl, 0, sizeof(fl));
        fl.l_type = (short)type;
        fl.l_whence = (short)whence;
        fl.l_start = start;
        fl.l_len = len;
        r = fcntl(fd, cmd, &fl);
        if (out != NULL)
                *out = fl;
        return r;
}

/* Whether F_GETLK for a write lock on [start, start + len) says this. */
static int
held(int fd, off_t start, off_t len, int type, off_t lstart, off_t llen,
    pid_t pid)
{
        struct flock fl;

        if (lk(fd, F_GETLK, F_WRLCK, SEEK_SET, start, len, &fl) != 0)
                return 0;
        if (type == F_UNLCK)
                return fl.l_type == F_UNLCK;
        return fl.l_type == type && fl.l_whence == SEEK_SET &&
            fl.l_start == lstart && fl.l_len == llen && fl.l_pid == pid;
}

static volatile sig_atomic_t lock_alarms;

static void
on_lock_alarm(int sig)
{
        (void)sig;
        lock_alarms++;
}

/*
 * Record locks. A child process tests what the parent holds; each
 * child's exit status is a bit for each check it failed.
 */
static void
test_locks(void)
{
        const char *name = path("/libctest.lock");
        pid_t me = getpid(), pid;
        struct sigaction sa;
        struct flock fl;
        int fd, fd2, fd3, fd4, ro, pfd[2], st, n;
        char c;

        fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(write(fd, "0123456789abcdefghijklmnopqrstuvwxyz0123456789"
            "abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuv",
            100) == 100);

        /* Bad requests. */
        CHECK(lk(fd, F_SETLK, 99, SEEK_SET, 0, 1, NULL) == -1 &&
            errno == EINVAL);
        CHECK(lk(fd, F_SETLK, F_WRLCK, 7, 0, 1, NULL) == -1 &&
            errno == EINVAL);
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, -1, 1, NULL) == -1 &&
            errno == EINVAL);
        CHECK(lk(fd, F_GETLK, F_UNLCK, SEEK_SET, 0, 1, NULL) == -1 &&
            errno == EINVAL);
        CHECK(lk(-1, F_SETLK, F_WRLCK, SEEK_SET, 0, 1, NULL) == -1 &&
            errno == EBADF);
        ro = open(name, O_RDONLY);
        CHECK(ro >= 0 && lk(ro, F_SETLK, F_WRLCK, SEEK_SET, 0, 1, NULL) ==
            -1 && errno == EBADF);
        CHECK(lk(ro, F_SETLK, F_RDLCK, SEEK_SET, 0, 1, NULL) == 0);
        close(ro);      /* drops that read lock, and any of ours */

        /* Our own locks never conflict with each other. */
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 0, 10, NULL) == 0);
        CHECK(lk(fd, F_SETLK, F_RDLCK, SEEK_SET, 5, 1, NULL) == 0);
        CHECK(held(fd, 0, 0, F_UNLCK, 0, 0, 0));

        /* Another process sees them, and is refused. */
        if ((pid = fork()) == 0) {
                int bad = 0;

                bad |= !held(fd, 0, 1, F_WRLCK, 0, 5, me);
                bad |= !held(fd, 5, 1, F_RDLCK, 5, 1, me) << 1;
                bad |= !held(fd, 6, 0, F_WRLCK, 6, 4, me) << 2;
                bad |= !held(fd, 10, 0, F_UNLCK, 0, 0, 0) << 3;
                bad |= !(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 9, 2, NULL) ==
                    -1 && (errno == EAGAIN || errno == EACCES)) << 4;
                bad |= (lk(fd, F_SETLK, F_RDLCK, SEEK_SET, 5, 1, NULL) !=
                    0) << 5;
                bad |= (lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 10, 10, NULL) !=
                    0) << 6;
                _exit(bad);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
        /* The child's locks went when it exited; ours are as they were. */
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 10, 10, NULL) == 0);
        CHECK(lk(fd, F_SETLK, F_UNLCK, SEEK_SET, 10, 10, NULL) == 0);

        /*
         * One read lock over all of it replaces them; unlocking the middle
         * splits it in two. SEEK_CUR, SEEK_END and a length before the
         * start name ranges too.
         */
        CHECK(lk(fd, F_SETLK, F_RDLCK, SEEK_SET, 0, 100, NULL) == 0);
        CHECK(lseek(fd, 40, SEEK_SET) == 40);
        CHECK(lk(fd, F_SETLK, F_UNLCK, SEEK_CUR, 0, 20, NULL) == 0);
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_END, -10, 10, NULL) == 0);
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 100, -5, NULL) == 0);
        if ((pid = fork()) == 0) {
                int bad = 0;

                bad |= !held(fd, 0, 1, F_RDLCK, 0, 40, me);
                bad |= !held(fd, 40, 20, F_UNLCK, 0, 0, 0) << 1;
                bad |= !held(fd, 60, 1, F_RDLCK, 60, 30, me) << 2;
                bad |= !held(fd, 90, 1, F_WRLCK, 90, 10, me) << 3;
                bad |= !held(fd, 100, 0, F_UNLCK, 0, 0, 0) << 4;
                _exit(bad);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /* A close of any descriptor for the file drops them all. */
        fd2 = open(name, O_RDONLY);
        CHECK(fd2 >= 0);
        close(fd2);
        if ((pid = fork()) == 0)
                _exit(!held(fd, 0, 0, F_UNLCK, 0, 0, 0));
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /* F_SETLKW waits until the lock is free. */
        CHECK(pipe(pfd) == 0);
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 0, 0, NULL) == 0);
        if ((pid = fork()) == 0) {
                int r;

                close(pfd[0]);
                (void)write(pfd[1], "w", 1);
                r = lk(fd, F_SETLKW, F_WRLCK, SEEK_SET, 0, 1, NULL);
                /* By now the parent has let go of byte 0 only. */
                _exit((r != 0) | !held(fd, 1, 0, F_WRLCK, 1, 0, me) << 1);
        }
        close(pfd[1]);
        CHECK(read(pfd[0], &c, 1) == 1);
        close(pfd[0]);
        usleep(200000);
        CHECK(waitpid(pid, &st, WNOHANG) == 0);         /* still waiting */
        CHECK(lk(fd, F_SETLK, F_UNLCK, SEEK_SET, 0, 1, NULL) == 0);
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /*
         * A circle: we hold byte 0 and the child byte 1; it waits for 0,
         * so our wait for 1 would never end.
         */
        CHECK(lk(fd, F_SETLK, F_UNLCK, SEEK_SET, 0, 0, NULL) == 0);
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 0, 1, NULL) == 0);
        CHECK(pipe(pfd) == 0);
        if ((pid = fork()) == 0) {
                int r;

                close(pfd[0]);
                r = lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 1, 1, NULL);
                (void)write(pfd[1], "w", 1);
                r |= lk(fd, F_SETLKW, F_WRLCK, SEEK_SET, 0, 1, NULL);
                _exit(r != 0);
        }
        close(pfd[1]);
        CHECK(read(pfd[0], &c, 1) == 1);
        close(pfd[0]);
        usleep(200000);
        CHECK(lk(fd, F_SETLKW, F_WRLCK, SEEK_SET, 1, 1, NULL) == -1 &&
            errno == EDEADLK);
        CHECK(lk(fd, F_SETLK, F_UNLCK, SEEK_SET, 0, 1, NULL) == 0);
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /* A signal ends a wait (no SA_RESTART): EINTR. */
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 0, 0, NULL) == 0);
        if ((pid = fork()) == 0) {
                int r;

                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = on_lock_alarm;
                sigemptyset(&sa.sa_mask);
                sigaction(SIGALRM, &sa, NULL);
                alarm(1);
                r = lk(fd, F_SETLKW, F_WRLCK, SEEK_SET, 0, 0, NULL);
                _exit(!(r == -1 && errno == EINTR && lock_alarms == 1));
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);

        /* fcntl's locks and flock's meet: each refuses the other. */
        if ((pid = fork()) == 0) {
                int bad = 0;

                bad |= !(flock(fd, LOCK_EX | LOCK_NB) == -1 &&
                    errno == EWOULDBLOCK);
                bad |= !(lockf(fd, F_TEST, 0) == -1 && errno == EACCES) << 1;
                _exit(bad);
        }
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
        CHECK(flock(fd, LOCK_UN) == 0);         /* ours are not flock's */
        CHECK(held(fd, 0, 1, F_UNLCK, 0, 0, 0));
        CHECK(lk(fd, F_SETLK, F_UNLCK, SEEK_SET, 0, 0, NULL) == 0);

        /*
         * A flock lock belongs to the open file: one a child sets on the
         * file it shares with us is ours too, outlives the child, and is
         * seen by our own fcntl (l_pid -1) as another owner's.
         */
        if ((pid = fork()) == 0)
                _exit(flock(fd, LOCK_SH | LOCK_NB) != 0);
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
        CHECK(held(fd, 0, 1, F_RDLCK, 0, 0, -1));
        CHECK(lseek(fd, 0, SEEK_SET) == 0 && lockf(fd, F_TLOCK, 0) == -1 &&
            (errno == EAGAIN || errno == EACCES));
        CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0);       /* converted */
        CHECK(flock(fd, LOCK_UN) == 0);
        CHECK(held(fd, 0, 0, F_UNLCK, 0, 0, 0));

        /*
         * Another open file of the same process is another owner. A dup
         * shares the lock: closing one of the two keeps it, closing the
         * last drops it.
         */
        fd2 = open(name, O_RDWR);
        fd3 = open(name, O_RDONLY);     /* flock needs no write access */
        CHECK(fd2 >= 0 && fd3 >= 0);
        CHECK(flock(fd3, LOCK_EX) == 0);
        CHECK(flock(fd2, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
        fd4 = dup(fd3);
        close(fd3);
        CHECK(flock(fd2, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK);
        close(fd4);
        CHECK(flock(fd2, LOCK_SH | LOCK_NB) == 0);

        /* A wait for a flock lock ends when the holder lets it go. */
        CHECK(flock(fd2, LOCK_EX) == 0);
        CHECK(pipe(pfd) == 0);
        if ((pid = fork()) == 0) {
                int own = open(name, O_RDONLY), r;

                close(pfd[0]);
                (void)write(pfd[1], "w", 1);
                r = flock(own, LOCK_EX);
                _exit(own < 0 || r != 0);
        }
        close(pfd[1]);
        CHECK(read(pfd[0], &c, 1) == 1);
        close(pfd[0]);
        usleep(200000);
        CHECK(waitpid(pid, &st, WNOHANG) == 0);         /* still waiting */
        CHECK(flock(fd2, LOCK_UN) == 0);
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
            WEXITSTATUS(st) == 0);
        close(fd2);

        /*
         * There are only so many locks: alternate bytes, each a lock of
         * its own, run out with ENOLCK; an unlock still works then, and
         * the close gives them all back.
         */
        for (n = 0; n < 20000; n++)
                if (lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 2 * n, 1, NULL) != 0)
                        break;
        CHECK(n < 20000 && errno == ENOLCK);
        CHECK(lk(fd, F_SETLK, F_UNLCK, SEEK_SET, 0, 0, NULL) == 0);
        CHECK(lk(fd, F_SETLK, F_WRLCK, SEEK_SET, 0, 0, NULL) == 0);
        CHECK(lk(fd, F_GETLK, F_RDLCK, SEEK_SET, 0, 0, &fl) == 0 &&
            fl.l_type == F_UNLCK);

        close(fd);
        CHECK(unlink(name) == 0);
}

/*
 * The *at calls, relative to a directory descriptor on ext2 (dir) whose
 * directory is renamed while open, with the current directory on tmpfs.
 */
static void
test_at_calls(void)
{
        struct stat st, st2;
        char buf[16];
        ino_t ino;
        int dfd, fd;

        CHECK(chdir("/") == 0);
        CHECK(mkdir(path("/libctest.at"), 0755) == 0);
        dfd = open(path("/libctest.at"), O_RDONLY | O_DIRECTORY);
        CHECK(dfd >= 0);
        if (dfd < 0)
                return;
        /* The descriptor keeps naming the directory after a rename. */
        CHECK(rename(path("/libctest.at"), path("/libctest.at2")) == 0);

        fd = openat(dfd, "f", O_RDWR | O_CREAT | O_EXCL, 0644);
        CHECK(fd >= 0);
        CHECK(write(fd, "abc", 3) == 3);
        close(fd);
        CHECK(openat(dfd, "f", O_RDWR | O_CREAT | O_EXCL, 0644) == -1 &&
            errno == EEXIST);
        CHECK(stat(path("/libctest.at2/f"), &st) == 0 && st.st_size == 3);
        CHECK(fstatat(dfd, "f", &st2, 0) == 0 && st2.st_ino == st.st_ino &&
            S_ISREG(st2.st_mode));
        ino = st.st_ino;
        CHECK(faccessat(dfd, "f", R_OK | W_OK, 0) == 0);
        CHECK(faccessat(dfd, "f", F_OK, AT_EACCESS) == 0);
        CHECK(faccessat(dfd, "none", F_OK, 0) == -1 && errno == ENOENT);
        CHECK(fchmodat(dfd, "f", 0600, 0) == 0);
        CHECK(fstatat(dfd, "f", &st, 0) == 0 && (st.st_mode & 07777) == 0600);
        CHECK(fchownat(dfd, "f", 7, 8, 0) == 0);
        CHECK(fstatat(dfd, "f", &st, 0) == 0 && st.st_uid == 7 &&
            st.st_gid == 8);

        CHECK(mkdirat(dfd, "d", 0755) == 0);
        CHECK(fstatat(dfd, "d", &st, 0) == 0 && S_ISDIR(st.st_mode));
        CHECK(mkfifoat(dfd, "p", 0644) == 0);
        CHECK(fstatat(dfd, "p", &st, 0) == 0 && S_ISFIFO(st.st_mode));

        /* Links: the symbolic one is followed only when asked. */
        CHECK(symlinkat("f", dfd, "l") == 0);
        CHECK(readlinkat(dfd, "l", buf, sizeof(buf)) == 1 && buf[0] == 'f');
        CHECK(fstatat(dfd, "l", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(st.st_mode));
        CHECK(fstatat(dfd, "l", &st, 0) == 0 && st.st_ino == ino);
        CHECK(fchownat(dfd, "l", 1, 2, AT_SYMLINK_NOFOLLOW) == 0);
        CHECK(fstatat(dfd, "l", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            st.st_uid == 1);
        CHECK(fstatat(dfd, "f", &st, 0) == 0 && st.st_uid == 7);
        CHECK(fchmodat(dfd, "l", 0644, AT_SYMLINK_NOFOLLOW) == -1 &&
            errno == EOPNOTSUPP);
        CHECK(linkat(dfd, "f", dfd, "d/f2", 0) == 0);
        CHECK(fstatat(dfd, "f", &st, 0) == 0 && st.st_nlink == 2);
        CHECK(linkat(dfd, "l", dfd, "l2", 0) == 0);
        CHECK(fstatat(dfd, "l2", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISLNK(st.st_mode));
        CHECK(linkat(dfd, "l", dfd, "f3", AT_SYMLINK_FOLLOW) == 0);
        CHECK(fstatat(dfd, "f3", &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            st.st_ino == ino);

        /* renameat, between the descriptor and the current directory. */
        CHECK(renameat(dfd, "d/f2", AT_FDCWD, path("/libctest.at2/g")) == 0);
        CHECK(fstatat(dfd, "g", &st, 0) == 0 && st.st_ino == ino);
        CHECK(renameat(dfd, "g", AT_FDCWD, "libctest.g") == -1 &&
            errno == EXDEV);

        /* An absolute path ignores the descriptor; errors. */
        fd = openat(-1, "/", O_RDONLY);
        CHECK(fd >= 0);
        if (fd >= 0) {
                /* tmpfs too: the current directory is the root. */
                CHECK(mkdirat(fd, "libctest.atd", 0755) == 0);
                CHECK(stat("libctest.atd", &st) == 0 && S_ISDIR(st.st_mode));
                CHECK(unlinkat(AT_FDCWD, "libctest.atd", AT_REMOVEDIR) == 0);
                close(fd);
        }
        fd = openat(dfd, "f", O_RDONLY);
        CHECK(fd >= 0);
        CHECK(openat(fd, "x", O_RDONLY) == -1 && errno == ENOTDIR);
        CHECK(fstatat(fd, "x", &st, 0) == -1 && errno == ENOTDIR);
        close(fd);
        CHECK(openat(999, "f", O_RDONLY) == -1 && errno == EBADF);
        CHECK(mkdirat(999, "x", 0755) == -1 && errno == EBADF);
        CHECK(unlinkat(dfd, "f", AT_REMOVEDIR) == -1 && errno == ENOTDIR);
        CHECK(unlinkat(dfd, "f", 0x40) == -1 && errno == EINVAL);
        CHECK(fstatat(dfd, "f", &st, 0x40) == -1 && errno == EINVAL);
        CHECK(linkat(dfd, "f", dfd, "f4", AT_SYMLINK_NOFOLLOW) == -1 &&
            errno == EINVAL);

        CHECK(unlinkat(dfd, "f", 0) == 0);
        CHECK(unlinkat(dfd, "f3", 0) == 0);
        CHECK(unlinkat(dfd, "g", 0) == 0);
        CHECK(unlinkat(dfd, "l", 0) == 0);
        CHECK(unlinkat(dfd, "l2", 0) == 0);
        CHECK(unlinkat(dfd, "p", 0) == 0);
        CHECK(unlinkat(dfd, "d", AT_REMOVEDIR) == 0);
        CHECK(fstatat(dfd, "d", &st, 0) == -1 && errno == ENOENT);
        close(dfd);
        CHECK(rmdir(path("/libctest.at2")) == 0);
}

/* getcwd() at the root, in a mounted file system, and below it. */
static void
test_cwd(void)
{
        char buf[256], want[256], small[4];

        CHECK(chdir("/") == 0);
        CHECK(getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, "/") == 0);
        CHECK(chdir(dir) == 0);
        CHECK(getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, dir) == 0);
        CHECK(mkdir("libctest.cwd", 0755) == 0);
        CHECK(mkdir("libctest.cwd/sub", 0755) == 0);
        CHECK(chdir("libctest.cwd/sub") == 0);
        snprintf(want, sizeof(want), "%s/libctest.cwd/sub", dir);
        CHECK(getcwd(buf, sizeof(buf)) != NULL && strcmp(buf, want) == 0);
        CHECK(getcwd(small, sizeof(small)) == NULL && errno == ERANGE);
        CHECK(chdir("/") == 0);
        CHECK(rmdir(path("/libctest.cwd/sub")) == 0);
        CHECK(rmdir(path("/libctest.cwd")) == 0);
}

static volatile int it_alrm, it_vt, it_prof;

static void
on_itimer(int sig)
{
        if (sig == SIGALRM)
                it_alrm++;
        else if (sig == SIGVTALRM)
                it_vt++;
        else if (sig == SIGPROF)
                it_prof++;
}

static int
set_ms(int which, long value, long interval)
{
        struct itimerval itv = {
                { interval / 1000, interval % 1000 * 1000 },
                { value / 1000, value % 1000 * 1000 },
        };

        return setitimer(which, &itv, NULL);
}

static long
tv_ms(const struct timeval *tv)
{
        return tv->tv_sec * 1000 + tv->tv_usec / 1000;
}

/* A forked child has no timers of its parent's. */
static int
child_itimers(void)
{
        struct itimerval itv;

        for (int w = ITIMER_REAL; w <= ITIMER_PROF; w++)
                if (getitimer(w, &itv) != 0 || tv_ms(&itv.it_value) != 0 ||
                    tv_ms(&itv.it_interval) != 0)
                        return 1;
        return 0;
}

/*
 * Interval timers: the real one repeating, the virtual one counting
 * only user time, the profiling one counting system time too, alarm()
 * sharing the real one, and none of them inherited by fork.
 */
static void
test_itimers(void)
{
        struct sigaction sa;
        struct itimerval itv, old;
        long t0, used;
        int n;

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_itimer;
        sa.sa_flags = SA_RESTART;
        CHECK(sigaction(SIGALRM, &sa, NULL) == 0 &&
            sigaction(SIGVTALRM, &sa, NULL) == 0 &&
            sigaction(SIGPROF, &sa, NULL) == 0);

        /* Bad arguments. */
        CHECK(set_ms(3, 10, 0) == -1 && errno == EINVAL);
        itv = (struct itimerval){ { 0, 0 }, { 0, 1000000 } };
        CHECK(setitimer(ITIMER_REAL, &itv, NULL) == -1 && errno == EINVAL);
        CHECK(getitimer(-1, &itv) == -1 && errno == EINVAL);

        /* Real: first in 50 ms, then every 30 ms. */
        it_alrm = 0;
        t0 = mono_ms();
        CHECK(set_ms(ITIMER_REAL, 50, 30) == 0);
        CHECK(getitimer(ITIMER_REAL, &itv) == 0 &&
            tv_ms(&itv.it_value) > 0 && tv_ms(&itv.it_value) <= 70 &&
            tv_ms(&itv.it_interval) == 30);
        while (it_alrm < 6 && mono_ms() - t0 < 5000)
                pause();
        used = mono_ms() - t0;
        n = it_alrm;
        CHECK(set_ms(ITIMER_REAL, 0, 0) == 0);
        if (n < 6 || used < 50 + 5 * 30 - 20 || used > 2000)
                printf("libctest: itimer real: %d signals in %ld ms\n", n,
                    used);
        CHECK(n >= 6 && used >= 50 + 5 * 30 - 20 && used <= 2000);
        CHECK(getitimer(ITIMER_REAL, &itv) == 0 &&
            tv_ms(&itv.it_value) == 0 && tv_ms(&itv.it_interval) == 0);

        /* alarm() is the real timer, in seconds. */
        CHECK(set_ms(ITIMER_REAL, 5000, 0) == 0);
        CHECK(alarm(0) == 5);
        CHECK(alarm(7) == 0);
        CHECK(set_ms(ITIMER_REAL, 0, 0) == 0);
        CHECK(getitimer(ITIMER_REAL, &old) == 0 &&
            tv_ms(&old.it_value) == 0);

        /* Virtual: sleeping does not count; spinning does. */
        it_vt = 0;
        CHECK(set_ms(ITIMER_VIRTUAL, 100, 0) == 0);
        {
                struct timespec req = { 0, 200000000 };

                nanosleep(&req, NULL);
        }
        CHECK(it_vt == 0);
        CHECK(getitimer(ITIMER_VIRTUAL, &itv) == 0 &&
            tv_ms(&itv.it_value) >= 80 && tv_ms(&itv.it_interval) == 0);
        /* Nor does time in the kernel. */
        burn_sys(300);
        CHECK(getitimer(ITIMER_VIRTUAL, &itv) == 0);
        if (it_vt != 0 || tv_ms(&itv.it_value) < 50)
                printf("libctest: itimer virtual: %d signals, %ld ms left "
                    "after system time\n", it_vt, tv_ms(&itv.it_value));
        CHECK(it_vt == 0 && tv_ms(&itv.it_value) >= 50);
        t0 = cpu_ms();
        while (it_vt == 0 && cpu_ms() - t0 < 5000)
                continue;
        used = cpu_ms() - t0;
        if (it_vt != 1 || used < 80)
                printf("libctest: itimer virtual: %d signals after %ld ms\n",
                    it_vt, used);
        CHECK(it_vt == 1 && used >= 80);
        CHECK(getitimer(ITIMER_VIRTUAL, &itv) == 0 &&
            tv_ms(&itv.it_value) == 0);

        /* Profiling: time in the kernel counts. */
        it_prof = 0;
        CHECK(set_ms(ITIMER_PROF, 100, 100) == 0);
        burn_sys(400);
        CHECK(set_ms(ITIMER_PROF, 0, 0) == 0);
        if (it_prof < 2)
                printf("libctest: itimer prof: %d signals\n", it_prof);
        CHECK(it_prof >= 2);

        /* The old value comes back; a child starts with none. */
        CHECK(set_ms(ITIMER_VIRTUAL, 3000, 1000) == 0);
        CHECK(set_ms(ITIMER_REAL, 3000, 0) == 0);
        n = in_child(child_itimers);
        CHECK(WIFEXITED(n) && WEXITSTATUS(n) == 0);
        itv = (struct itimerval){ { 0, 0 }, { 0, 0 } };
        CHECK(setitimer(ITIMER_VIRTUAL, &itv, &old) == 0 &&
            tv_ms(&old.it_value) > 2000 && tv_ms(&old.it_value) <= 3000 &&
            tv_ms(&old.it_interval) == 1000);
        CHECK(setitimer(ITIMER_REAL, &itv, &old) == 0 &&
            tv_ms(&old.it_value) > 2000 && tv_ms(&old.it_value) <= 3010);

        sa.sa_handler = SIG_DFL;
        sigaction(SIGALRM, &sa, NULL);
        sigaction(SIGVTALRM, &sa, NULL);
        sigaction(SIGPROF, &sa, NULL);
}

static void
test_stream_signals(void)
{
        const struct timespec now = { 0, 0 }, wait = { 2, 0 };
        const int mask = S_INPUT | S_RDNORM | S_OUTPUT;
        char buf[4096] = { 0 };
        struct pollfd pollfd;
        sigset_t set, old;
        siginfo_t info;
        int fd, copy, events, status, writes;
        pid_t child;

        CHECK(ioctl(-1, I_SETSIG, mask) == -1 && errno == EBADF);
        fd = open("/dev/null", O_RDONLY);
        CHECK(fd >= 0 && ioctl(fd, I_SETSIG, mask) == -1 && errno == ENOSTR);
        if (fd >= 0)
                close(fd);
        fd = open("/dev/strloop", O_RDWR | O_NONBLOCK);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE);
        CHECK(pread(fd, buf, 1, 0) == -1 && errno == ESPIPE);
        sigemptyset(&set);
        sigaddset(&set, SIGPOLL);
        if (sigprocmask(SIG_BLOCK, &set, &old) != 0) {
                CHECK(0);
                close(fd);
                return;
        }
        CHECK(ioctl(fd, I_GETSIG, &events) == -1 && errno == EINVAL);
        CHECK(ioctl(fd, I_SETSIG, -1) == -1 && errno == EINVAL);
        CHECK(ioctl(fd, I_SETSIG, mask) == 0);
        CHECK(ioctl(fd, I_GETSIG, &events) == 0 && events == mask);
        CHECK(ioctl(fd, I_GETSIG, (int *)0) == -1 && errno == EFAULT);
        CHECK(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN);
        CHECK(read(fd, buf, 1) == -1 && errno == EAGAIN);

        /*
         * The first write reaches the empty head at once. Writing on
         * fills the head (5120 bytes) and then the driver's queue (4096)
         * until the stream pushes back.
         */
        CHECK(write(fd, buf, sizeof(buf)) == sizeof(buf));
        CHECK(sigtimedwait(&set, &info, &now) == SIGPOLL &&
            info.si_code == POLL_IN && info.si_band == 0);
        for (writes = 1; writes < 8 && write(fd, buf, sizeof(buf)) ==
            sizeof(buf); writes++)
                continue;
        CHECK(writes == 3 && errno == EAGAIN);
        CHECK(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN);
        pollfd = (struct pollfd){ fd, POLLIN | POLLOUT, 0 };
        CHECK(poll(&pollfd, 1, 0) == 1 && pollfd.revents == POLLIN);
        CHECK(write(fd, "x", 1) == -1 && errno == EAGAIN);
        /*
         * Reading the head empty lets the driver send the rest up, and
         * its queue, drained, lets the writer go on: S_OUTPUT (alone, as
         * the arrival at the head would signal too).
         */
        CHECK(ioctl(fd, I_SETSIG, S_OUTPUT) == 0);
        CHECK(read(fd, buf, sizeof(buf)) == sizeof(buf));
        CHECK(read(fd, buf, sizeof(buf)) == sizeof(buf));
        CHECK(sigtimedwait(&set, &info, &wait) == SIGPOLL &&
            info.si_code == POLL_OUT && info.si_band == 0);
        CHECK(ioctl(fd, I_SETSIG, mask) == 0);
        CHECK(poll(&pollfd, 1, 0) == 1 &&
            pollfd.revents == (POLLIN | POLLOUT));
        CHECK(read(fd, buf, sizeof(buf)) == sizeof(buf));
        CHECK(read(fd, buf, sizeof(buf)) == -1 && errno == EAGAIN);
        CHECK(poll(&pollfd, 1, 0) == 1 && pollfd.revents == POLLOUT);

        child = fork();
        if (child == 0) {
                if (ioctl(fd, I_GETSIG, &events) != -1 || errno != EINVAL ||
                    ioctl(fd, I_SETSIG, S_INPUT) != 0 || write(fd, "x", 1) != 1 ||
                    sigtimedwait(&set, &info, &now) != SIGPOLL ||
                    info.si_code != POLL_IN)
                        _exit(1);
                _exit(0);
        }
        CHECK(child > 0 && waitpid(child, &status, 0) == child &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(sigtimedwait(&set, &info, &now) == SIGPOLL &&
            info.si_code == POLL_IN);
        CHECK(read(fd, buf, 1) == 1 && buf[0] == 'x');

        copy = dup(fd);
        CHECK(copy >= 0 && close(copy) == 0);
        CHECK(ioctl(fd, I_GETSIG, &events) == -1 && errno == EINVAL);
        CHECK(ioctl(fd, I_SETSIG, S_INPUT) == 0);
        CHECK(ioctl(fd, I_SETSIG, 0) == 0);
        CHECK(write(fd, "y", 1) == 1);
        CHECK(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN);
        close(fd);
        CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
}

static void
on_urgent(int sig)
{
        (void)sig;
}

static void
test_socket_urgent(void)
{
        const struct timespec now = { 0, 0 };
        struct sigaction action = { 0 }, previous;
        struct pollfd pfd;
        sigset_t set, old;
        char buf[8];
        int fd[2], alias, status;
        pid_t child, group = getpgrp();

        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
            0, fd) != 0) {
                CHECK(0);
                return;
        }
        CHECK(fcntl(fd[0], F_GETFD) == FD_CLOEXEC);
        CHECK((fcntl(fd[1], F_GETFL) & O_NONBLOCK) != 0);
        CHECK(fcntl(fd[1], F_GETOWN) == 0);
        CHECK(sigaction(SIGURG, NULL, &previous) == 0);
        action.sa_handler = on_urgent;
        sigemptyset(&action.sa_mask);
        CHECK(sigaction(SIGURG, &action, NULL) == 0);
        sigemptyset(&set);
        sigaddset(&set, SIGURG);
        CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);

        CHECK(fcntl(fd[1], F_SETOWN, getpid()) == 0);
        alias = dup(fd[1]);
        CHECK(alias >= 0 && fcntl(alias, F_GETOWN) == getpid());
        if (alias >= 0)
                close(alias);
        CHECK(write(fd[0], "ab", 2) == 2);
        CHECK(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN);
        child = fork();
        if (child == 0) {
                if (send(fd[0], "!", 1, MSG_OOB) != 1 ||
                    sigtimedwait(&set, NULL, &now) != -1 || errno != EAGAIN)
                        _exit(1);
                _exit(0);
        }
        CHECK(child > 0 && waitpid(child, &status, 0) == child &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(sigtimedwait(&set, NULL, &now) == SIGURG);
        CHECK(send(fd[0], "cd", 2, 0) == 2);
        pfd = (struct pollfd){ fd[1], POLLPRI, 0 };
        CHECK(poll(&pfd, 1, 0) == 1 && pfd.revents == POLLPRI);
        CHECK(recv(fd[1], buf, sizeof(buf), MSG_OOB | MSG_PEEK) == 1 &&
            buf[0] == '!');
        CHECK(recv(fd[1], buf, sizeof(buf), MSG_OOB) == 1 && buf[0] == '!');
        CHECK(sockatmark(fd[1]) == 0);
        CHECK(read(fd[1], buf, sizeof(buf)) == 2 && memcmp(buf, "ab", 2) == 0);
        CHECK(sockatmark(fd[1]) == 1);
        CHECK(recv(fd[1], buf, sizeof(buf), 0) == 2 && memcmp(buf, "cd", 2) == 0);
        CHECK(sockatmark(fd[1]) == 0 && poll(&pfd, 1, 0) == 0);

        CHECK(fcntl(fd[1], F_SETOWN, -group) == 0);
        CHECK(fcntl(fd[1], F_GETOWN) == -group);
        CHECK(send(fd[0], "?", 1, MSG_OOB) == 1);
        CHECK(sigtimedwait(&set, NULL, &now) == SIGURG);
        CHECK(recv(fd[1], buf, sizeof(buf), MSG_OOB) == 1 && buf[0] == '?');
        CHECK(fcntl(fd[1], F_SETOWN, 0) == 0);
        CHECK(send(fd[0], "x", 1, MSG_OOB) == 1);
        CHECK(sigtimedwait(&set, NULL, &now) == -1 && errno == EAGAIN);
        close(fd[1]);
        CHECK(read(fd[0], buf, sizeof(buf)) == 0);
        CHECK(send(fd[0], "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
        close(fd[0]);
        CHECK(sigaction(SIGURG, &previous, NULL) == 0);
        CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
}

/* Send data with descriptors (SCM_RIGHTS); 0 or -1 as sendmsg. */
static ssize_t
send_fds(int s, const char *data, size_t len, const int *fds, int n)
{
        union {
                struct cmsghdr  h;
                char            b[CMSG_SPACE(8 * sizeof(int))];
        } u;
        struct iovec iov = { (void *)data, len };
        struct msghdr m;

        memset(&m, 0, sizeof(m));
        memset(&u, 0, sizeof(u));
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = u.b;
        m.msg_controllen = CMSG_SPACE((size_t)n * sizeof(int));
        u.h.cmsg_len = CMSG_LEN((size_t)n * sizeof(int));
        u.h.cmsg_level = SOL_SOCKET;
        u.h.cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(&u.h), fds, (size_t)n * sizeof(int));
        return sendmsg(s, &m, 0);
}

/*
 * Receive up to len bytes and up to *n descriptors (room for max), with
 * flags; *n is set to those received, *mflags to msg_flags.
 */
static ssize_t
recv_fds(int s, char *data, size_t len, int *fds, int *n, int max,
    int flags, int *mflags)
{
        union {
                struct cmsghdr  h;
                char            b[CMSG_SPACE(8 * sizeof(int))];
        } u;
        struct iovec iov = { data, len };
        struct msghdr m;
        struct cmsghdr *c;
        ssize_t got;

        memset(&m, 0, sizeof(m));
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = u.b;
        m.msg_controllen = max > 0 ? CMSG_LEN((size_t)max * sizeof(int)) : 0;
        *n = 0;
        if ((got = recvmsg(s, &m, flags)) < 0)
                return got;
        *mflags = m.msg_flags;
        for (c = CMSG_FIRSTHDR(&m); c != NULL; c = CMSG_NXTHDR(&m, c))
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                        int k = (int)((c->cmsg_len - CMSG_LEN(0)) /
                            sizeof(int));

                        memcpy(fds + *n, CMSG_DATA(c), (size_t)k * sizeof(int));
                        *n += k;
                }
        return got;
}

/*
 * Descriptors passed over a local stream socket: a pipe's ends arrive
 * as new descriptors for the same pipe, with the byte they rode with; a
 * read stops before the next byte that has some; too small a control
 * buffer closes the rest (MSG_CTRUNC); read() closes them all;
 * MSG_CMSG_CLOEXEC marks them; a child receives one from its parent;
 * bad descriptors and data-less rights are refused; a socket passed
 * stays usable, and cycles of sockets in flight are collected.
 */
static void
test_rights(void)
{
        int sv[2], p[2], fds[8], n = 0, mf = 0, status = -1, bad = 99;
        char buf[16];
        pid_t pid;

        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        CHECK(pipe(p) == 0);
        CHECK(send_fds(sv[0], "AB", 2, p, 2) == 2);
        CHECK(write(sv[0], "CD", 2) == 2);
        CHECK(recv_fds(sv[1], buf, sizeof(buf), fds, &n, 8, 0, &mf) == 4 &&
            memcmp(buf, "ABCD", 4) == 0 && n == 2 && mf == 0 &&
            fds[0] != p[0] && fds[1] != p[1]);
        if (n == 2) {
                CHECK(write(fds[1], "x", 1) == 1 && read(p[0], buf, 1) == 1 &&
                    buf[0] == 'x');
                CHECK(write(p[1], "y", 1) == 1 && read(fds[0], buf, 1) == 1 &&
                    buf[0] == 'y');
                CHECK(fcntl(fds[0], F_GETFD) == 0);
                close(fds[0]);
                close(fds[1]);
        }

        /* Two messages with descriptors are not read as one. */
        CHECK(send_fds(sv[0], "12", 2, &p[0], 1) == 2);
        CHECK(send_fds(sv[0], "34", 2, &p[1], 1) == 2);
        CHECK(recv_fds(sv[1], buf, sizeof(buf), fds, &n, 8, 0, &mf) == 2 &&
            memcmp(buf, "12", 2) == 0 && n == 1);
        if (n == 1)
                close(fds[0]);
        CHECK(recv_fds(sv[1], buf, sizeof(buf), fds, &n, 8, MSG_CMSG_CLOEXEC,
            &mf) == 2 && memcmp(buf, "34", 2) == 0 && n == 1);
        if (n == 1) {
                CHECK(fcntl(fds[0], F_GETFD) == FD_CLOEXEC);
                close(fds[0]);
        }

        /* Room for one of two: the other is closed, MSG_CTRUNC. */
        CHECK(send_fds(sv[0], "t", 1, p, 2) == 1);
        CHECK(recv_fds(sv[1], buf, sizeof(buf), fds, &n, 1, 0, &mf) == 1 &&
            n == 1 && (mf & MSG_CTRUNC) != 0);
        if (n == 1)
                close(fds[0]);
        /* None asked for: all closed. read() too. */
        CHECK(send_fds(sv[0], "u", 1, p, 2) == 1);
        CHECK(recv_fds(sv[1], buf, sizeof(buf), fds, &n, 0, 0, &mf) == 1 &&
            n == 0 && (mf & MSG_CTRUNC) != 0);
        CHECK(send_fds(sv[0], "v", 1, p, 2) == 1);
        CHECK(read(sv[1], buf, sizeof(buf)) == 1 && buf[0] == 'v');

        /* Refused: a bad descriptor, rights with no data. */
        fds[0] = 9999;
        CHECK(send_fds(sv[0], "w", 1, fds, 1) == -1 && errno == EBADF);
        CHECK(send_fds(sv[0], "", 0, p, 1) == -1 && errno == EINVAL);

        /* From parent to child: the child writes "z" down the pipe. */
        if ((pid = fork()) == 0) {
                int got[8], k = 0, f = 0;
                char c;

                close(sv[0]);
                bad = recv_fds(sv[1], &c, 1, got, &k, 8, 0, &f) == 1 &&
                    k == 1 && write(got[0], "z", 1) == 1 ? 0 : 1;
                _exit(bad);
        }
        CHECK(pid > 0 && send_fds(sv[0], "k", 1, &p[1], 1) == 1);
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(read(p[0], buf, 1) == 1 && buf[0] == 'z');

        /*
         * A socket passed and in use: its peer, closed here, is still
         * reachable through the queue, then the child.
         */
        {
                int q[2], got[8], k = 0, f = 0;

                CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, q) == 0);
                CHECK(send_fds(sv[0], "q", 1, &q[1], 1) == 1);
                close(q[1]);
                if ((pid = fork()) == 0) {
                        char c;

                        close(sv[0]);
                        bad = recv_fds(sv[1], &c, 1, got, &k, 8, 0,
                            &f) == 1 && k == 1 &&
                            write(got[0], "live", 4) == 4 ? 0 : 1;
                        _exit(bad);
                }
                CHECK(pid > 0 && waitpid(pid, &status, 0) == pid &&
                    WIFEXITED(status) && WEXITSTATUS(status) == 0);
                CHECK(read(q[0], buf, 4) == 4 && memcmp(buf, "live", 4) == 0);
                close(q[0]);
        }

        /*
         * Cycles: a socket's own end queued to it, and two pairs each
         * holding the other's end. Closed, no one can reach them; the
         * kernel's self-test counts the open files after.
         */
        {
                int a[2], b[2];

                CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0 &&
                    socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
                CHECK(send_fds(a[0], "1", 1, &b[1], 1) == 1);
                CHECK(send_fds(b[0], "2", 1, &a[1], 1) == 1);
                close(a[0]);
                close(a[1]);
                close(b[0]);
                close(b[1]);
        }
        CHECK(send_fds(sv[0], "s", 1, &sv[1], 1) == 1);
        close(p[0]);
        close(p[1]);
        close(sv[0]);
        close(sv[1]);
}

/*
 * sendmsg and recvmsg, gathered and scattered over several pieces, on
 * a connected pair: no ancillary data comes back, and a control buffer
 * that is not a cmsghdr is refused.
 */
static void
test_msg_calls(int a, int b)
{
        static char s1[] = "abc", s2[] = "defgh";
        char one[3], two[5], ctl[16];
        struct iovec out[2] = { { s1, 3 }, { s2, 5 } };
        struct iovec in[2] = { { one, sizeof(one) }, { two, sizeof(two) } };
        struct msghdr m;

        memset(&m, 0, sizeof(m));
        m.msg_iov = out;
        m.msg_iovlen = 2;
        CHECK(sendmsg(a, &m, 0) == 8);
        memset(&m, 0, sizeof(m));
        m.msg_iov = in;
        m.msg_iovlen = 2;
        m.msg_control = ctl;
        m.msg_controllen = sizeof(ctl);
        m.msg_flags = -1;
        CHECK(recvmsg(b, &m, 0) == 8 && memcmp(one, "abc", 3) == 0 &&
            memcmp(two, "defgh", 5) == 0 && m.msg_controllen == 0 &&
            m.msg_flags == 0);
        memset(&m, 0, sizeof(m));
        m.msg_iov = out;
        m.msg_iovlen = 1;
        m.msg_control = ctl;
        m.msg_controllen = sizeof(ctl);
        CHECK(sendmsg(a, &m, 0) == -1 && errno == EINVAL);

        /* MSG_WAITALL waits for all four bytes, written in two parts;
         * with MSG_DONTWAIT it gives what is there. */
        {
                char w[4];
                int status = -1;
                pid_t pid;

                CHECK(write(a, "wx", 2) == 2);
                CHECK(recv(b, w, 4, MSG_WAITALL | MSG_DONTWAIT) == 2 &&
                    memcmp(w, "wx", 2) == 0);
                CHECK(write(a, "wx", 2) == 2);
                if ((pid = fork()) == 0) {
                        usleep(100000);
                        _exit(write(a, "yz", 2) == 2 ? 0 : 1);
                }
                CHECK(recv(b, w, 4, MSG_WAITALL) == 4 &&
                    memcmp(w, "wxyz", 4) == 0);
                CHECK(pid > 0 && waitpid(pid, &status, 0) == pid &&
                    WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
}

static void
test_named_socket(const char *prefix)
{
        struct sockaddr_un addr = { .sun_family = AF_UNIX }, peer;
        char original[sizeof(addr.sun_path)], buf[4];
        socklen_t size = sizeof(peer);
        struct pollfd pfd;
        struct stat st;
        int listener, client, accepted;

        snprintf(original, sizeof(original), "%s/local-%d", prefix, getpid());
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/listener-%d",
            prefix, getpid());
        unlink(original);
        unlink(addr.sun_path);
        listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        client = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(listener >= 0 && client >= 0);
        if (listener < 0 || client < 0)
                goto out;
        CHECK(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        CHECK(bind(client, (struct sockaddr *)&addr, sizeof(addr)) == -1 &&
            errno == EADDRINUSE);
        CHECK(lstat(addr.sun_path, &st) == 0 && S_ISSOCK(st.st_mode));
        CHECK(listen(listener, 2) == 0);
        CHECK(accept(listener, NULL, NULL) == -1 && errno == EAGAIN);
        CHECK(rename(addr.sun_path, original) == 0);
        CHECK(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == -1 &&
            errno == ENOENT);
        strcpy(addr.sun_path, original);
        CHECK(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        pfd = (struct pollfd){ listener, POLLIN, 0 };
        CHECK(poll(&pfd, 1, 0) == 1 && pfd.revents == POLLIN);
        CHECK(unlink(original) == 0);
        accepted = accept4(listener, (struct sockaddr *)&peer, &size,
            SOCK_CLOEXEC);
        CHECK(accepted >= 0);
        if (accepted >= 0) {
                CHECK(peer.sun_family == AF_UNIX &&
                    size == offsetof(struct sockaddr_un, sun_path));
                CHECK(fcntl(accepted, F_GETFD) == FD_CLOEXEC);
                CHECK(write(client, "ok", 2) == 2);
                CHECK(read(accepted, buf, 2) == 2 && memcmp(buf, "ok", 2) == 0);
                CHECK(send(accepted, "go", 2, 0) == 2);
                CHECK(recv(client, buf, 2, 0) == 2 && memcmp(buf, "go", 2) == 0);
                test_msg_calls(client, accepted);
                close(accepted);
                CHECK(read(client, buf, sizeof(buf)) == 0);
        }
out:
        if (client >= 0)
                close(client);
        if (listener >= 0)
                close(listener);
        unlink(original);
        unlink(addr.sun_path);
}

static void
test_pipe_flags(void)
{
        int fd[2];
        char byte;

        if (pipe2(fd, O_NONBLOCK | O_CLOEXEC) != 0) {
                CHECK(0);
                return;
        }
        for (int i = 0; i < 2; i++) {
                CHECK(fcntl(fd[i], F_GETFD) == FD_CLOEXEC);
                CHECK((fcntl(fd[i], F_GETFL) & O_NONBLOCK) != 0);
        }
        CHECK(read(fd[0], &byte, 1) == -1 && errno == EAGAIN);
        CHECK(write(fd[1], "x", 1) == 1);
        CHECK(read(fd[0], &byte, 1) == 1 && byte == 'x');
        close(fd[1]);
        CHECK(read(fd[0], &byte, 1) == 0);
        close(fd[0]);
}

static void
test_aio_completion(void)
{
        const struct timespec timeout = { 3, 0 };
        struct aiocb cb = { 0 };
        const struct aiocb *waitfor[] = { &cb };
        char path[128], data[] = "aio", buf[4] = { 0 };
        sigset_t set, old;
        siginfo_t info;
        int fd, readonly, status;
        pid_t child;

        snprintf(path, sizeof(path), "%s/aio-%d", dir, getpid());
        fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
        CHECK(fd >= 0);
        if (fd < 0)
                return;
        unlink(path);
        sigemptyset(&set);
        sigaddset(&set, SIGUSR2);
        CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);
        cb.aio_fildes = fd;
        cb.aio_offset = 2;
        cb.aio_buf = data;
        cb.aio_nbytes = sizeof(data);
        cb.aio_sigevent.sigev_notify = SIGEV_SIGNAL;
        cb.aio_sigevent.sigev_signo = SIGUSR2;
        cb.aio_sigevent.sigev_value.sival_ptr = &cb;
        CHECK(aio_write(&cb) == 0);
        CHECK(sigtimedwait(&set, &info, &timeout) == SIGUSR2 &&
            info.si_code == SI_ASYNCIO && info.si_value.sival_ptr == &cb);
        CHECK(aio_error(&cb) == 0 && aio_return(&cb) == sizeof(data));
        CHECK(aio_error(&cb) == -1 && errno == EINVAL);

        cb.aio_buf = buf;
        cb.aio_sigevent.sigev_notify = SIGEV_NONE;
        CHECK(aio_read(&cb) == 0);
        CHECK(aio_suspend(waitfor, 1, &timeout) == 0);
        CHECK(aio_error(&cb) == 0 && aio_return(&cb) == sizeof(buf));
        CHECK(memcmp(buf, data, sizeof(buf)) == 0);

        readonly = open("/dev/null", O_RDONLY);
        if (readonly >= 0) {
                cb.aio_fildes = readonly;
                CHECK(aio_read(&cb) == -1 && errno == EOPNOTSUPP);
                close(readonly);
        }
        cb.aio_fildes = fd;

        child = fork();
        if (child == 0) {
                if (aio_fsync(O_SYNC, &cb) != 0 ||
                    aio_suspend(waitfor, 1, &timeout) != 0 ||
                    aio_error(&cb) != 0 || aio_return(&cb) != 0)
                        _exit(1);
                _exit(0);
        }
        CHECK(child > 0 && waitpid(child, &status, 0) == child &&
            WIFEXITED(status) && WEXITSTATUS(status) == 0);
        CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
        close(fd);
}

/* iconv of in to out between two sets: what it returns, and the output. */
static size_t
convert(const char *to, const char *from, const void *in, size_t inlen,
    char *out, size_t *outlen, size_t *left)
{
        iconv_t cd = iconv_open(to, from);
        char *ip = (char *)in, *op = out;
        size_t room = *outlen, r;

        CHECK(cd != (iconv_t)-1);
        if (cd == (iconv_t)-1)
                return (size_t)-2;
        errno = 0;
        r = iconv(cd, &ip, &inlen, &op, &room);
        *outlen = (size_t)(op - out);
        *left = inlen;
        CHECK(iconv_close(cd) == 0);
        return r;
}

static void
convert_is(const char *to, const char *from, const void *in, size_t inlen,
    const void *want, size_t wantlen, size_t result, int error, size_t left)
{
        char out[64];
        size_t outlen = sizeof(out), l, r;

        r = convert(to, from, in, inlen, out, &outlen, &l);
        if (r != result || (r == (size_t)-1 && errno != error) || l != left ||
            outlen != wantlen || memcmp(out, want, wantlen) != 0) {
                printf("libctest: iconv %s to %s: %zd, errno %d, %zu out, "
                    "%zu left\n", from, to, (ssize_t)r, errno, outlen, l);
                failures++;
        }
}

static void
test_iconv(void)
{
        const size_t bad = (size_t)-1;
        wchar_t wide[] = { 'a', 0x20ac, 0x1f600 };
        char all[256], utf8[1024], back[256], small[4];
        size_t n, l;

        errno = 0;
        CHECK(iconv_open("UTF-8", "no-such-set") == (iconv_t)-1 &&
            errno == EINVAL);
        convert_is("UTF-8", "latin1", "caf\xe9", 4, "caf\xc3\xa9", 5, 0, 0, 0);
        convert_is("ISO-8859-15", "utf-8", "\xe2\x82\xac", 3, "\xa4", 1, 0, 0, 0);
        convert_is("UTF-8", "CP1252", "\x80\x93", 2, "\xe2\x82\xac\xe2\x80\x9c",
            6, 0, 0, 0);
        convert_is("UTF-8", "KOI8-R", "\xc1", 1, "\xd0\xb0", 2, 0, 0, 0);
        convert_is("UTF-16BE", "UTF-8", "\xf0\x9f\x98\x80", 4, "\xd8\x3d\xde\x00",
            4, 0, 0, 0);
        convert_is("UTF-8", "UTF-16LE", "\x3d\xd8\x00\xde", 4,
            "\xf0\x9f\x98\x80", 4, 0, 0, 0);
        convert_is("UTF-16", "UTF-8", "ab", 2, "\xfe\xff\0a\0b", 6, 0, 0, 0);
        convert_is("UTF-8", "UTF-16", "\xff\xfe" "a\0", 4, "a", 1, 0, 0, 0);
        convert_is("UTF-8", "WCHAR_T", wide, sizeof(wide),
            "a\xe2\x82\xac\xf0\x9f\x98\x80", 8, 0, 0, 0);
        /* What cannot be converted: stop, leave out, or stand in. */
        convert_is("ASCII", "UTF-8", "a\xc3\xa9z", 4, "a", 1, bad, EILSEQ, 3);
        convert_is("ASCII//IGNORE", "UTF-8", "a\xc3\xa9z", 4, "az", 2, bad,
            EILSEQ, 0);
        convert_is("ASCII//TRANSLIT", "UTF-8", "a\xc3\xa9z", 4, "a?z", 3, 1,
            0, 0);
        /* Broken off, and wrong: overlong, a surrogate, past the end. */
        convert_is("UTF-16LE", "UTF-8", "a\xe2\x82", 3, "a\0", 2, bad, EINVAL, 2);
        convert_is("UTF-32LE", "UTF-8", "\xe0\x80\x80", 3, "", 0, bad, EILSEQ, 3);
        convert_is("UTF-32LE", "UTF-8", "\xed\xa0\x80", 3, "", 0, bad, EILSEQ, 3);
        convert_is("UTF-32LE", "UTF-8", "\xf4\x90\x80\x80", 4, "", 0, bad,
            EILSEQ, 4);
        convert_is("UTF-8", "UTF-16BE", "\xdc\x00", 2, "", 0, bad, EILSEQ, 2);
        /* No room: whole characters only. */
        n = sizeof(small);
        CHECK(convert("UTF-8", "latin1", "abc\xe9", 4, small, &n, &l) == bad &&
            errno == E2BIG && n == 3 && l == 1);
        /* A set with every byte used, there and back. */
        for (int i = 0; i < 256; i++)
                all[i] = (char)i;
        n = sizeof(utf8);
        CHECK(convert("UTF-8", "CP437", all, 256, utf8, &n, &l) == 0);
        size_t m = sizeof(back);
        CHECK(convert("CP437", "UTF-8", utf8, n, back, &m, &l) == 0 &&
            m == 256 && memcmp(all, back, 256) == 0);
}

/* The BSD numbers: random ones, and strtonum. */
static void
test_random_numbers(void)
{
        unsigned char a[600], b[600];
        const char *error;
        int zero = 0, seen = 0;

        memset(a, 0, sizeof(a));
        CHECK(getrandom(a, sizeof(a), 0) == sizeof(a));
        CHECK(getrandom(b, sizeof(b), GRND_NONBLOCK) == sizeof(b));
        CHECK(memcmp(a, b, sizeof(a)) != 0);
        for (size_t i = 512; i < sizeof(a); i++)
                zero += a[i] == 0;
        CHECK(zero < 20);
        errno = 0;
        CHECK(getrandom(a, 1, 0x100) == -1 && errno == EINVAL);
        arc4random_buf(a, sizeof(a));
        CHECK(memcmp(a, b, sizeof(a)) != 0);
        for (int i = 0; i < 200; i++) {
                uint32_t v = arc4random_uniform(6);

                CHECK(v < 6);
                seen |= 1 << v;
        }
        CHECK(seen == 0x3f && arc4random_uniform(1) == 0);

        CHECK(strtonum("42", 0, 50, &error) == 42 && error == NULL);
        CHECK(strtonum("-3", -5, 5, NULL) == -3);
        CHECK(strtonum("51", 0, 50, &error) == 0 && errno == ERANGE &&
            strcmp(error, "too large") == 0);
        CHECK(strtonum("99999999999999999999", 0, LLONG_MAX, &error) == 0 &&
            strcmp(error, "too large") == 0);
        CHECK(strtonum("-1", 0, 50, &error) == 0 &&
            strcmp(error, "too small") == 0);
        CHECK(strtonum("4x", 0, 50, &error) == 0 && errno == EINVAL &&
            strcmp(error, "invalid") == 0);
}

int
main(int argc, char **argv)
{
        dir = argc > 1 ? argv[1] : "";
        test_env(argc, argv);
        test_tempnames();
        test_strings();
        test_iconv();
        test_utf8_locale();
        test_random_numbers();
        test_heap();
        test_files();
        test_unget_flush();
        test_procs();
        test_signals();
        test_misc();
        test_clocks();
        test_pipes();
        test_pipe_flow();
        test_pipe_flags();
        test_fifos();
        test_poll();
        test_stream_signals();
        test_socket_urgent();
        test_named_socket("");
        test_named_socket(dir);
        test_rights();
        test_ppoll();
        test_rlimits();
        test_file_ops();
        test_locks();
        test_getopt();
        test_mktime();
        test_at_calls();
        test_cwd();
        test_itimers();
        test_aio_completion();
        printf("libctest: %d failures\n", failures);
        return failures;
}
