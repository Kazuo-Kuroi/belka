# Belka

![Belka logo, with nested black, white, and yellow triangles on a blue background](doc/images/belka-logo.jpg)

Belka **0.3-CURRENT** is an MIT-licensed System V-style operating system
for x86-64. UnixWare guides its interfaces and ABI, while IRIX guides
multiprocessing, scheduling, virtual memory, and the VFS.

| In this repository | Contents |
| --- | --- |
| [`sys/`](sys/) | Kernel, amd64 platform code, device drivers, filesystems, and IPv4 and IPv6 networking with the Stateful Packet Filter. |
| [`usr/`](usr/) and [`etc/`](etc/) | System programs, libraries, tests, manual pages, and boot configuration. |
| [`contrib/`](contrib/) | Third-party software, including mlibc, the illumos link-editor, Ksenon utilities, mksh, tcsh, NetBSD utilities, and the Ukiyo-e desktop. |
| [`mk/`](mk/) and [`tools/`](tools/) | Build rules, image builders, and host-side test tools. |

## Build and run

The build uses GNU make, GCC 14 or later or Clang, GNU binutils and m4,
and `curl`. The C library build also requires muon 0.7 or later and
samurai. The image and boot targets use host tools including
`xorriso`, e2fsprogs, QEMU, and OVMF. The Ksenon utilities submodule
uses SSH. [Host setup and QEMU options](doc/qemu-setup.md)

```sh
git submodule update --init
make                         # Build the kernel
make run                     # Boot to a serial login prompt (root, no password)
make -j1 test-all            # Run the QEMU test suite
make live-image              # Build a bootable USB disk image under build/
```

Use `make TOOLCHAIN=clang` to build with Clang or `make LINKER=gnu`
to select the GNU link-editor for the kernel and system programs.
Root and live images default to native XFS. Set `ROOT_FS=ext2fs` to
build an ext2 image. [Project guide and full target list](doc/project-guide.md)

## Hardware support

Belka has booted on an **Intel NUC NUC6i5SYH**. QEMU's q35 machine is
the main development and test platform.

| Area | Devices and status |
| --- | --- |
| Platform | x86-64, Limine boot under UEFI, ACPI, and SMP. |
| Console and input | Serial and boot framebuffer consoles. PS/2 keyboards for the console. USB HID keyboards, mice, tablets, media keys, and pens and touch screens (first contact only) as `/dev/input` event devices. |
| Storage | PCI virtio-blk, SATA AHCI, NVMe, and USB mass storage. |
| USB | xHCI host controllers and USB hubs. |
| Ethernet | PCI virtio-net, Intel `e1000g` (including QEMU's 82540EM and 82574L, and the NUC's I219-V), and Realtek RTL8139. |
| Graphics | **Work in progress.** GPU drivers run as user processes over `libgfx`. `skld` drives Intel Skylake and Kaby Lake displays: HDMI and DVI modes, the hardware cursor, and the blitter. It serves applications through `libdisplay`. `rv100d` is a reference driver for the ATI Radeon RV100. |
| Audio | **Work in progress.** Intel AC’97, Intel HDA, and USB Audio Class 1 drivers can discover supported hardware and play a diagnostic tone. |

Belka currently has no general-purpose audio stack or application audio
API. Use `make test-audio` to verify diagnostic playback in QEMU.

## Desktop

[Ukiyo-e](https://setsunasoftware.com/ukiyoe/) is Belka's desktop: a
display server, a window manager, a desktop, and a toolkit, which draws
through `skld`. `ukdm`, its display manager, shows a graphical login
and starts each user's session with the display and the input devices.
To start it at boot, set `ukdm=YES` in `/etc/rc.conf`; to try it once,
run `ukdm -f` as root. Each user's `~/.session` chooses the session,
and the default is `exec ukiyoe`. Only the US keyboard layout is
supported for now.

## Filesystem support

| Filesystem | Status |
| --- | --- |
| Belka native XFS | Read-write, with journal recovery and extended timestamps. Default for root and live images. |
| Stock XFS V4 | Read-only and read-write mounts for supported volume profiles. |
| Stock XFS V5 | Mounts are rejected with a diagnostic identifying V5. |
| ext2 | Read-write support and an alternate root image format. |
| FAT12, FAT16, FAT32 | Read-write support with long filenames via `dosfs`. |
| ISO 9660 | Read-only block-device mounts with Rock Ridge names, links, and POSIX metadata. |
| tmpfs | Volatile read-write filesystem. |
| devfs and procfs | Virtual filesystems for device nodes and process interfaces. |

[XFS design and compatibility limits](doc/design/xfs-v4.md)
[ISO 9660 mount options and media support](doc/iso9660.md)

## Project documentation

- [Project guide](doc/project-guide.md)
- [Native development tools](doc/native-development.md)
- [Stateful Packet Filter guide](doc/stateful-packet-filter.md)
- [Design decisions](doc/design/decisions.md) and [filesystem hierarchy](doc/design/hierarchy.md)
- [C coding style](CODING_STYLE.md)

Developed with assistance from Codex and Claude Code.

Copyright © 2026 [Setsuna Software L.C.](https://setsunasoftware.com).
[MIT license](LICENSE).
