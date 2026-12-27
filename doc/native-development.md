# Native development tools

The host build requires GNU make 4.3 or newer for grouped generated targets.

Belka supplies NetBSD bmake, m4 and tsort, Berkeley yacc, and flex. GNU
make 4.4.1 is available as gmake and make because Belka's and GCC's build
systems require it. GNU make keeps its GPL licence; the other tools keep
their individual BSD, ISC or MIT-style notices. The install command is
the MIT/X11 install-sh script, rather than NetBSD's hashing and mtree
implementation. Its strip option needs a separately installed strip tool.

The native illumos ld, ar, nm and sgsmsg use the existing port's MIT
compatibility layer. The root image includes their CDDL sources and
licence under /usr/src/illumos-ld. ranlib invokes ar -s to rebuild archive
symbol indexes. The optional compiler package adds GCC 14.2.0 and GNU
as 2.43. It also installs the Issue 6 `c99` driver, which selects ISO
C99 mode and preserves library operand order. The SDK supplies `liby.a`
for generated yacc parsers and `libl.a` for generated lex scanners.
illumos ld remains the system link-editor.

## Linker bootstrap

/usr/include and /usr/lib64 contain libc headers, shared and static libc,
start files, compiler runtime builtins, and the lex runtime library
(libl.a, also available as libfl.a). The linker archives and its initial
objects are under /usr/lib64/illumos-ld.

Inside Belka, in a writable directory:

```
gmake -f /usr/src/illumos-ld/relink.mk
mv ld.stage2 ld.bootstrap
gmake -f /usr/src/illumos-ld/relink.mk LD=./ld.bootstrap
cmp ld.bootstrap ld.stage2
```

This verifies native relinking and a reproducible second link, using
objects initially cross-compiled on the host. It is not yet a source
self-host. Use the same output filename for the comparison because the
link-editor records it in the ELF symbol table.

The boot tests also exercise parallel make jobs, scanner and parser
generation, archive indexing and extraction, relocatable links, and
running statically and dynamically linked programs. Native m4 regenerates
libelf's translator and compares it with the host-generated source;
native sgsmsg generates an archive-tool message header and C table.

## Native compiler package

Build the optional compiler package on the host:

```
make native-compiler
make test-native-compiler
make root-image
```

The first target downloads the releases listed with SHA-256 hashes in
`tools/toolchain/sources`, verifies them, and applies the small target ports
under `contrib/gcc` and `contrib/binutils`. Sources stay in
`build/toolchain-src`; cached archives stay in `build/distfiles`. Ordinary
kernel builds do not download a compiler. Allow several gigabytes of disk
space and a substantial first build. `NATIVE_JOBS` controls parallelism.

The build first produces a host cross compiler and target runtime, then
cross-builds the native C and C++ front ends and assembler. GMP 6.2.1,
MPFR 4.1.0 and MPC 1.2.1 are built with the compiler and installed as
static libraries with headers. Upstream licences accompany the package.
GCC and GNU as retain their GNU licences.

The package is staged in `build/native-compiler-sdk` and copied into root
images when present. Compiler images use 512 MB instead of the normal
128 MB. Remove the staging directory to omit the optional package.
Native commands include `gcc`, `cc`, `g++`, `c++` and `as`. GCC uses
/usr/lib64 for system libraries and /usr/lib64/ld.so.1 as interpreter.
Only amd64 LP64 is enabled. GCC's runtime is shared: libgcc_s.so.1 (the
unwinder) and libstdc++.so.6 are the base's, in /usr/lib64, so a C++
program runs without the compiler installed; the compiler adds their link
names and the static archives. g++ links them by default and -static
links the archives; C programs keep the static libgcc and need no
libgcc_s. Multilib, LTO, plugins, NLS and optional GCC runtime projects
are disabled.

GCC's exception-registration CRT objects coexist with Belka's libc array
boundaries. Its executable finalizer calls the executable's C++ destructors
before unregistering unwind tables; shared libraries omit executable-only
array markers. The loader supports the narrow amd64 relocations emitted by
GCC and restores non-writable segment permissions after text relocations.
Native tools use fork and exec; posix_spawn remains disabled. They avoid
sbrk-based heap-size probes. Physical-memory sysconf queries return an
indeterminate value until a kernel query exists.

The compiler acceptance script exercises C99, static linking, compiler
pipes, shared-object TLS, C++17 exceptions and threads, multiprecision
libraries and diagnostic exit status. Run it with `make test-native-compiler`.

## Build the linker from source

Inside Belka with the compiler package installed:

```
gmake -C /usr/src/illumos-ld/port O=/tmp/native-ld \
    HOSTCC=gcc LDLIBS= CFLAGS=-O2 -j2
/tmp/native-ld/ld -64 -r -o /tmp/native-link.o /usr/lib64/crt1.o
```

This builds the generators, libraries and linker from their C sources,
using native gcc, as, gmake, m4, sgsmsg and ar. The resulting linker has
passed relocatable links, static and dynamic executable links, a shared
library and its client, and relinking the linker itself. The earlier bootstrap
relink recipe remains useful for comparing successive links of the same
object set.

## Native muon, samurai and libc

Normal images include muon 0.7.1 and samurai 1.3. `samu` is also installed
as `ninja`, reporting its Ninja compatibility version. Samurai retains
its ISC licence and Apache reference-code attribution; muon is GPLv3.
Muon uses external samurai and its Belka linker backend selects illumos
options. Optional download libraries, native backtraces and documentation
generation are disabled. Samurai uses fork/exec on Belka; posix_spawn is
not introduced.

Prepare the offline libc source kit on the host after building the native
compiler package:

```
make native-libc-kit
make root-image
```

The kit contains the current mlibc sources and its four existing pinned
subprojects, with their licences and Meson overlays. Packaging verifies
the subproject revisions against the wrap files and records them in
`/usr/src/mlibc-build/REVISIONS`. It omits Git metadata. Image builds consume
an already staged kit without launching a compiler bootstrap. Compiler
images provide 32768 inodes for extracting and building these sources.

Inside Belka:

```
sh /usr/src/mlibc-build/native-build.sh
sh /usr/src/mlibc-build/native-check.sh
```

The build runs native muon, samurai, GCC and illumos ld, with two jobs by
default (`JOBS` overrides this). Static and shared builds install into
`/var/tmp/mlibc-native/sysroot`. The source tree and build directories also
stay under `/var/tmp/mlibc-native`; pass a different absolute directory to
both scripts if desired. Use a fresh work directory after updating the
source kit or build profiles; existing directories retain their sources
and configuration. Wrap downloads are disabled. The shared build
uses the existing GNU-option adapter for mlibc's explicit version scripts;
the adapter obtains symbols through POSIX `nm -P`, supported by native nm.

The check compiles and runs static and dynamic programs using the staged
headers and libraries. The dynamic executable names the staged interpreter
and library path explicitly. Both exercise allocation, pthreads, TLS and
signal delivery. The check also rebuilds and runs Belka's libc regression
program against both libraries, supplying its directory and separate-mount
fixtures under /tmp. The installed system libc is left in place.

## GCC source bootstrap

Prepare the additional object tools and offline compiler sources:

```
make native-object-tools
make native-gcc-kit
make root-image
make MEM=4G run
```

The object-tool package supplies GNU objcopy, objdump, readelf, size,
strings and strip from the pinned binutils 2.43 release. It keeps illumos
ld, ar and nm in place. Use GNU strip on the bootstrap's relocatable
objects and archives; the image builder continues to leave illumos-linked
dynamic executables intact.

The source kit contains the patched GCC 14.2.0 tree and its pinned GMP,
MPFR and MPC sources. It is prepared separately from the host cross-build
source tree. Staging it selects an 8 GB root image with 262144 inodes.
Remove `build/native-gcc-source-sdk` to omit that optional source kit from
subsequent images.

Inside Belka, configure or run the source bootstrap:

```
MODE=configure sh /usr/src/gcc-bootstrap/native-gcc-build.sh
JOBS=1 sh /usr/src/gcc-bootstrap/native-gcc-build.sh
sh /usr/src/gcc-bootstrap/native-gcc-check.sh
```

The machine-description generator alone needs more than a gigabyte of
memory. Use 4 GB of guest RAM and start with one build job. The completed
bootstrap also ran with 8 GB and two jobs under QEMU TCG.

The default work directory is `/var/tmp/gcc-bootstrap`; an optional first
argument selects another directory. The default target is bootstrap-lean,
which builds three stages and compares the later compiler objects. The
script supports all-stage1, all-stage2 and all-stage3 through MODE for
inspection or resuming individual stages. Installation goes under
`/var/tmp/gcc-bootstrap/install`, preserving the installed bootstrap
compiler. Use a fresh directory after changing the source kit or configure
options. Existing build trees retain their configuration and objects.

The check verifies that the staged installation supplies the compiler's
private programs, libraries and Belka CRT objects. It then runs the native
compiler regression suite with that installation first in PATH, including
static and dynamic C/C++, PIE, TLS, exceptions and shared libraries.
It also checks that user library directories precede system defaults.

Belka's CRT array-boundary objects are now built and installed by libgcc
alongside GCC's exception-registration CRT. The port also uses POSIX tail
syntax in GCC's assembler probe. Compiler work remains on fork/exec with
posix_spawn and sbrk probes disabled.

## Bootstrap verification and remaining work

GCC 14.2.0 completed its native three-stage bootstrap and stage-two/stage-three
object comparison on Belka. After that comparison, a driver library-search
correction was rebuilt natively and the staged compiler and runtimes passed
all 46 native checks. The full three-stage comparison has not been repeated
with that driver-only change; GCC's DejaGNU suite has not been run.

The next acceptance stage is rebuilding Belka's userland with the native
tools and expanding compiler regression coverage.
PathScale is not a bootstrap dependency. Networking is outside these stages.
