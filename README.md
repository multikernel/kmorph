![kmorph logo](logo.png)

# kmorph: Transforming Kernels Without Reboots

kmorph transforms a running multikernel Linux machine from one kernel into
another without a reboot. A second kernel, the **successor**, is armed
beside the kernel running the machine, the **predecessor**, and takes the
machine over from it: its CPUs, its memory and its devices.

The takeover happens in two ways:

- **On a crash.** When the predecessor panics or hangs, the successor
  notices the silence, fences the predecessor's CPUs and carries on running
  the machine. No reboot, no operator, about one second from detection to a
  running successor, and the predecessor's memory can be kept as a vmcore
  for post-mortem inspection.
- **On request.** `systemctl start kmorph-upgrade` hands the machine to a
  successor running a new kernel: a kernel upgrade without a reboot.

Either way the successor then becomes the machine's kernel, and can arm a
successor of its own, so a machine can go from kernel to kernel for as many
generations as it runs.

kmorph consists of two programs and one configuration file:

- **kmorph** runs on the predecessor. It builds the successor's image,
  arms, disarms and reports on the successor, keeps the successor's copy of
  the network configuration current, and requests an upgrade.
- **kmorphd** runs inside the successor. It watches the predecessor and
  takes over when the predecessor falls silent or hands over.

kmorph is standalone. It drives the kernel's multikernel interfaces
directly and needs no other tool.

## Contents

- [Requirements](#requirements)
- [Building](#building)
- [Getting started](#getting-started)
- [Upgrading the kernel](#upgrading-the-kernel)
- [Configuration](#configuration)
- [Commands](#commands)
- [Standby services](#standby-services)
- [Network identity](#network-identity)
- [Files that outlive the kernel](#files-that-outlive-the-kernel)
- [Successor console](#successor-console)
- [Crash dumps](#crash-dumps)
- [What happens at a takeover](#what-happens-at-a-takeover)
- [How it works](#how-it-works)
- [Limitations](#limitations)

## Requirements

- A multikernel Linux kernel built with `CONFIG_MULTIKERNEL=y` and
  `CONFIG_MULTIKERNEL_VSOCKETS=y`, or `=m` with `mk_transport` loaded, with
  the host tree interface (the `multikernel,host-tree` node in
  instance-create), on x86-64 or arm64.
  `CONFIG_CRASH_DUMP=y` for registers and VMCOREINFO in the dump.
- In the successor kernel: the multikernel filesystem and the vsock
  transport, built in or as modules, and the
  serial driver for the [console](#successor-console) built in, since
  earlycon comes up before any module; for `console = tty0`,
  `CONFIG_DRM_SIMPLEDRM` and `CONFIG_FRAMEBUFFER_CONSOLE` built in, and a
  multikernel kernel that takes a `framebuffer` node in instance-create.
- On the predecessor: root, dracut or initramfs-tools for the successor
  image unless `initrd` names one. On x86-64 the kernel image is an ELF
  vmlinux or a bzImage compressed with gzip, zstd, lz4, xz or lzma.
- For [standby services](#standby-services): dracut on the predecessor, and
  a successor kernel based on Linux 7.0 or later, which can `pivot_root`
  out of an initramfs, with `CONFIG_TMPFS=y`. For them to serve before the
  takeover, a predecessor kernel whose `mk_vnet` takes
  `IFLA_MK_VNET_LOWER` and `IFLA_MK_VNET_DRAIN`, with
  `CONFIG_INET_TCP_DIAG`, and a successor kernel with
  `CONFIG_VIRTIO_NET=y`.

## Building

```bash
make                 # build/bin/kmorph, build/bin/kmorphd and a static kmorphd
make check           # unit tests
make install         # binaries to $(PREFIX)/bin, default /usr/local
make packages        # a .deb and an .rpm in build/pkg, with nfpm
```

The dependencies are libc, libzstd, liblz4, liblzma and zlib for kmorph
(`libzstd-dev liblz4-dev liblzma-dev zlib1g-dev` on Debian and Ubuntu),
musl-gcc for the static kmorphd the successor runs, and the libfdt sources
vendored under lib/fdt. `make install`
honours `PREFIX` and `DESTDIR` and puts an annotated `kmorph.conf.example`
in `/etc/kmorph`.

To build for another architecture, set `CROSS_COMPILE` as for the kernel;
`STATIC=1` links both programs statically. kmorph needs the compression
libraries of the target, as static libraries for `STATIC=1`:

```bash
make CROSS_COMPILE=aarch64-linux-gnu- STATIC=1
```

## Getting started

The package route is the one kdump uses. `make install PREFIX=/usr`
installs, from `dist/`:

- a dracut module and an initramfs-tools hook that put kmorphd into an
  initramfs, used only for the successor's image, leaving the host's own
  boot initramfs alone;
- `kmorph.service`, which arms at boot, keeps the successor's
  [network identity](#network-identity) current while armed, and disarms
  on stop;
- `kmorph-dump.service`, which writes a [crash dump](#crash-dumps) after a
  takeover, before `kmorph.service` arms again;
- a kernel hook, for kernel-install and for Debian's `postinst.d`, that
  points the `kernel` key at the kernel just installed and rebuilds the
  successor image for it.

1. Write `/etc/kmorph/kmorph.conf`. The hook writes `kernel`; the
   operator writes the remaining keys once:

   ```ini
   cpus    = 1
   memory  = 512MB
   devices = enp9s0
   console = ttyS0
   console_login = /bin/sh
   ```

   `memory` must hold the unpacked successor image; `kmorph arm` warns
   when it cannot. Without `console_login` the line still shows the
   successor's kernel messages.

2. Arm, through the service or by hand, and check:

   ```
   # systemctl enable --now kmorph
   # kmorph status
   image: distro, /var/lib/kmorph/successor.img built 2026-11-09 14:14, current
   successor: active (instance generation-1, id 1)
   kmorphd: ARMED predecessor=alive last_probe=123ms error=0
   ```

From here the successor probes the predecessor ten times a second. If the
predecessor dies, the successor takes over on its own. To stand down, run
`kmorph disarm` or stop the service.

### The successor image

The successor boots the distro's own initramfs with kmorphd inside, kept at
`/var/lib/kmorph/successor.img`. There is no build step to run: `kmorph arm`
builds it with dracut or mkinitramfs, whichever the host has, when it is
missing or stale, that is when it was built for another kernel, another build
of the same one or other `modules`, `standby`, `standby_files` or
`network_root`, or when kmorphd, the kernel's modules or another file it was
built from has changed since. The modules come from `/lib/modules/<version>`,
with the version read from the kernel image, whatever the file is called. A
vsock transport that is a module of the successor's kernel goes into the image
on its own, and so do the drivers the successor needs before it can load any
from the disk: those of the `devices` it owns from boot, of the NICs it
restores, and of the root disk in a standby image. `kmorph arm` warns of a
device the successor's kernel has no driver for. The config is appended at every arm, so changing it never leaves
the image stale.

In the successor, the initramfs's init starts kmorphd and holds its boot on
`kmorphd --wait` until the takeover is done. The successor has then adopted
every device of the predecessor, so the initramfs mounts the root disk and
starts the system's own init, which brings the network, the mounts and the
services back as at any boot: the machine continues as itself, its user
space restarted on a kernel already running. That init starts
`kmorph.service` too, which arms the next successor.

A root device that has not appeared 90 seconds after the takeover ends in the
initramfs's emergency shell. `rd.timeout` (dracut) or `rootdelay`
(initramfs-tools, at least 30) in `cmdline` sets another number of seconds; both
count from the takeover.

With `standby` set, the image is a standby root instead, which starts the
named services while the successor is armed; see
[Standby services](#standby-services).

`initrd` names an image of the operator's own, for a host without dracut
or mkinitramfs, or for testing. kmorph loads it as it is, with the config
and the network identity appended. Its init must be kmorphd, or start
kmorphd and hold its boot on `kmorphd --wait` until the takeover, and it
must carry the modules the successor kernel needs, the vsock transport
included where it is one, and the `console_login`
program.

## Upgrading the kernel

`kmorph-upgrade.service` hands the machine to the armed successor while
the predecessor is healthy. The whole upgrade is:

```
# dnf upgrade kernel               # or apt; the kernel hook rebuilds the image
# systemctl restart kmorph         # arm a successor running the new kernel
# systemctl start kmorph-upgrade
```

The unit first has journald close its journal, which the successor's
journald otherwise finds unclean and is busy over for seconds,
[drains](#serving-before-the-takeover) the standby services, and then
runs `kmorph upgrade`. Anything else that has to be put in order while the
predecessor still runs is a step of the operator's own, added by a drop-in,
and one that fails stops the upgrade:

```
# /etc/systemd/system/kmorph-upgrade.service.d/store.conf
[Service]
ExecStartPre=/usr/local/bin/quiesce-store
```

`kmorph upgrade` run by hand skips all of these steps, so the unit is the
way to upgrade.

`kmorph upgrade` refuses when no successor is armed, or when another kernel
runs under this one and would lose its host. Otherwise it waits for the
connections of [drained](#serving-before-the-takeover) standby services,
sends kmorphd the latest network identity, syncs, and freezes every writable filesystem on a
block device, so that the successor mounts them with nothing in flight and
no journal to replay. It then asks kmorphd to take over.

kmorphd accepts only when it is armed and its last probe found the
predecessor alive, so a handover cannot race a takeover that already
suspects a crash. Once it accepts, the takeover runs as after a crash,
except that nothing crashed and no dump is written. On success the
predecessor is fenced and the command never returns. If no fence comes
within ten seconds, the command thaws the filesystems and fails, and the
predecessor stays the machine's kernel.

The successor's `kmorph status` then reports `predecessor=handed-over`.

## Configuration

The file is `/etc/kmorph/kmorph.conf`, `key = value`, one per line, `#`
starts a comment. Both programs read the same file; each uses the keys for
its side. `kernel`, `cpus` and `memory` are required to arm, everything
else has a default. `kmorph.conf.example` lists every key.

### Successor (used by kmorph arm)

| Key | Default | Meaning |
|---|---|---|
| `cpus` | | CPUs for the successor, e.g. `1` or `12-15,20`. CPU *n* is the *n*-th of the machine's CPUs in physical id order (APIC id on x86, MPIDR on arm64), counting from 0, so the same number names the same CPU in every generation. `kmorph arm` prints the physical ids. |
| `memory` | | Memory for the successor, e.g. `128MB`, `4GB`. |
| `kernel` | | Kernel image: an ELF vmlinux, or a bzImage from which the vmlinux is extracted; an Image on arm64. |
| `initrd` | | An image of the operator's own, loaded as it is in place of the one kmorph builds. See [The successor image](#the-successor-image). |
| `cmdline` | | Parameters for the successor on top of what it inherits of this kernel's command line: the root file system and init (`root`, `rootfstype`, `rootflags`, `ro`, `rw`, `init`, `rd.*`, `ip`, `nfsroot`), what user space reads there (`systemd.*`, `net.ifnames`, `biosdevname`), the security policy (`selinux`, `enforcing`, `apparmor`, `security`, `lsm`, `audit`) and how the IOMMUs run (`intel_iommu`, `intremap`, `iommu`, `iommu.*`). The rest describes this kernel's machine, resources and boot, which the successor's own tree describes anew; a driver option or anything else the successor needs goes here. A parameter here replaces an inherited one of the same name. With `root` in the result, kmorph adds `rd.retry`, `rd.timeout` and `rootdelay` values that keep the initramfs waiting for the root disk until 90 seconds after the takeover, or without end with `initrd`; with `console` set, an earlycon for it, see [Successor console](#successor-console); with `dump` set, `iomem=relaxed`; on x86, `retain_initmem` and `acpi_no_memhotplug`, with which its kernel starts ACPI at the takeover; for every DAXFS it keeps, a `kmorph.daxfs` word, see [Files that outlive the kernel](#files-that-outlive-the-kernel). `kmorph arm` prints the result. |
| `devices` | | Devices handed to the successor, comma separated, as PCI addresses (`0000:09:00.0`) or as the names sysfs knows them by: a network interface (`enp61s0f1`), a block device (`nvme0n1`), a framebuffer (`fb0`), a USB bus (`usb1`). A name resolves to the PCI function behind it. The successor owns these from boot, a NIC to be reachable while armed for instance; it adopts every other device at the takeover. |
| `modules` | | Kernel modules the distro image builders add to the successor image, comma separated. The vsock transport and the drivers of `devices`, of the NICs and, with `standby`, of the root disk need no mention. Ignored with `initrd`, whose image carries its own. |
| `standby` | | systemd units the successor runs before the takeover, comma separated. See [Standby services](#standby-services). |
| `standby_files` | | Further files or directories the standby image carries, such as plugins from a package other than the unit's. |
| `standby_interfaces` | the interface holding the default route | Network interfaces whose addresses the standby services share before the takeover, comma separated. See [Serving before the takeover](#serving-before-the-takeover). |
| `daxfs` | `all` | The DAXFS filesystems kept through the takeover: `all` that are mounted, `none`, or the ones at these mount points, comma separated. See [Files that outlive the kernel](#files-that-outlive-the-kernel). |
| `network_root` | `no` | `yes` when the root is on the network, so that the successor image keeps dracut's own networking to mount it. Otherwise kmorphd alone brings the network up until the disk's network manager takes it over. |
| `console` | | Serial line that shows the successor's kernel messages, e.g. `ttyS0` or `ttyAMA0`, or `tty0` for the screen, see [Successor console](#successor-console). |
| `console_baud` | `115200` | Speed of that line. |
| `console_login` | | Program run on that line after the takeover; needs an 8250 UART at an I/O port. Unset: no login. The image must carry it; the one kmorph builds does. |

### Detection and takeover (used by kmorphd)

| Key | Default | Meaning |
|---|---|---|
| `probe_interval` | `100ms` | How often the predecessor is probed. A probe unanswered by the next one has timed out. |
| `probe_timeouts` | `5` | Consecutive timeouts before the predecessor is declared dead. |
| `fence_retries` | `3` | Retries of a fence that could not park every CPU. |
| `dump` | | File on the machine's own file systems to receive the predecessor's memory as a vmcore before it is reclaimed. Unset: reclaim at once. See [Crash dumps](#crash-dumps). |
| `reset_devices` | `yes` | Reset each adopted device before its driver binds, through its `reset` file in sysfs, or clear Bus Master Enable on a function the kernel has no way to reset. `no` leaves each device as the crash left it, for its driver to probe. |

## Commands

### kmorph, on the predecessor

```
kmorph image   [--config PATH]
kmorph arm     [--config PATH]
kmorph disarm  [--config PATH]
kmorph status  [--config PATH]
kmorph watch   [--config PATH]
kmorph upgrade [--config PATH]
kmorph config KEY [--config PATH]
```

**image** rebuilds the successor image. `kmorph arm` builds it when it is
missing or stale, so there is rarely a need to run it; the kernel hook
does, so that the first arm on a new kernel need not wait for the build.
With `initrd` set it does nothing.

**arm** prepares the machine and boots the successor. If the machine has no
multikernel pool yet, kmorph mounts `/sys/fs/multikernel` and creates a
pool holding the successor's CPUs, its memory plus one memory granule of
headroom for the kernel's own use, and its devices. When the pool fits
above 4 GB, up to 48 MB of the successor's memory comes from below it, for
devices that can only reach that far. With an AMD IOMMU the successor cannot
take over without it, so arm fails if there is none to give. If a pool
exists, kmorph uses it and adds any configured PCI device the pool lacks. It then creates the instance, builds the image
when it is missing or stale, loads the kernel and the image with the config
appended to it, and boots the successor. It succeeds once kmorphd in the
successor answers and sees this kernel alive, and fails when that takes
more than a minute, leaving the successor in place for a look at its
console until `kmorph disarm`. While a successor exists, arm fails and
leaves it untouched, and so does starting `kmorph.service`. It also fails
while the predecessor's memory waits for its [dump](#crash-dumps), and
on a machine where an IOMMU other than an Arm SMMUv3, an Intel VT-d or
an AMD-Vi unit translates for a PCI device, as the successor could not
take that IOMMU over. The instance is named after the generation it
starts: a host's successor is `generation-1`, and a kernel that is
`generation-N` arms `generation-N+1`, so each kernel finds the successor
it armed. The config is appended as a second cpio archive the kernel
unpacks after the first, so the successor always boots with the config
arm just read. With the image already built, the command takes about as
long as the successor takes to boot.

**config** prints what the config sets KEY to, a list with spaces between
its items, after checking the whole config. The image builders and units
read the config through it.

**disarm** halts the successor, unloads its image and removes the instance,
returning its resources to the pool.

**status** prints the image arm loads and whether it is current, the
instance state from the kernel and, over vsock, the daemon's own state:

```
image: distro, /var/lib/kmorph/successor.img built 2026-11-09 14:14, current
successor: active (instance generation-1, id 1)
kmorphd: ARMED predecessor=alive last_probe=12ms error=0
```

**watch** stays in the foreground, listens to rtnetlink and sends the
successor the machine's [network identity](#network-identity) whenever it
changes. `kmorph.service` runs it once armed.

**upgrade** hands the machine over to the armed successor. See
[Upgrading the kernel](#upgrading-the-kernel).

### kmorphd, in the successor

```
kmorphd [--config PATH] [--foreground | --wait]
```

kmorphd refuses to run in a kernel that was not armed by kmorph, since it
finds nothing to take over. As the image's init, which is how the standby
image runs it, it mounts proc, sysfs, devtmpfs and a tmpfs on `/run`, stays in
the foreground and reaps orphans. Started by another init it daemonises
unless `--foreground` is given; with `--wait` the command returns only once
the takeover is done, or fails when kmorphd stops before, so that an
initramfs can hold its boot on it.

Either way it logs to the kernel log and writes its state to
`/run/kmorph/state`:

```
TAKEN_OVER predecessor=silent last_probe=181ms error=0
```

The first word is the state, `predecessor` is the last probe result
(`alive`, `silent` or `handed-over`), `last_probe` the time since it,
`error` the errno the last step failed with, else the first failure to take
a device or restore a NIC's identity, else `ENODEV` while a device that had
a driver under the predecessor has had none in the successor, else 0. The
kernel log names such devices. A driver that binds later, from a module on
the disk for example, clears the error, and a device pinned to a driver
through `driver_override` is not checked. The states are ARMED,
SUSPECT (one or more timeouts), FENCING, FENCE_FAILED, FENCED and
TAKEN_OVER. Once the takeover is done, kmorphd also creates
`/run/kmorph/taken-over`, for whatever runs next to wait for.

TAKEN_OVER means that the predecessor is fenced and its CPUs and memory are
adopted, or with `dump` set, that its memory is left for
`kmorph-dump.service`. A device that could not be taken or that no driver
has bound does not hold it up, and shows in `error`. The root file system is
mounted only afterwards, so the state says nothing about it.

## Standby services

Restarting user space after the takeover costs as long as the slowest
service takes to start. Services named in `standby` are instead started in
the successor while it is armed, and keep running through the takeover:

```ini
standby = nginx.service
```

`kmorph arm` then builds a standby image: a standby root, built with
dracut from the host's own files, holding systemd, each unit with its
drop-ins and environment files, its programs and their libraries,
everything the packages of the unit and its main program ship, `/etc`, and
`standby_files`, packed as the successor's initramfs.

kmorphd, as the successor's init, makes that root read-only, brings up the
[standby link](#serving-before-the-takeover), and forks: PID 1 becomes the
image's systemd, which brings up the standby services, and the child goes
on probing the predecessor without a gap. The successor owns no disk and
no NIC at this point, so a standby service must start without either: it
binds its ports on the machine's addresses. Without a link kmorphd allows
`ip_nonlocal_bind` for that.

Until the takeover it can write only to `/run`, `/tmp` and the journal, all
of which move onto the disk's root with it. A write anywhere else fails with
"Read-only file system", rather than being lost at the takeover. A service
that opens log, cache or state files elsewhere when it starts needs a
drop-in that sends its logs to the journal and the rest to `/run`; `/etc` is
in the image, drop-ins included. `kmorph status` names the standby units
that failed while the successor is armed. They start again from the disk
after the takeover, if the machine starts them at boot.

At the takeover, a path unit on `/run/kmorph/taken-over` starts
`kmorph-switch.service`, which mounts the root named by `root=` on the
successor's command line, moves every process onto it with `pivot_root`,
deletes the files of the image to free their memory, re-executes systemd
from the disk and starts `default.target`. The disk's
own units bring the rest of the machine up; the standby services were never
stopped, and they are reloaded so they reopen their logs on the disk.

Constraints:

- A service that must be the only one to use its data, such as a database,
  does not belong in `standby`: it runs in both kernels while the successor
  is armed.
- The files kept in DAXFS are not there before the takeover, see
  [Files that outlive the kernel](#files-that-outlive-the-kernel).
- A unit that runs in a mount namespace of its own (`PrivateTmp=`,
  `ProtectSystem=` and the like) is not reached by `pivot_root`:
  the image build warns about it and `kmorph-switch` restarts it after the
  takeover, which costs it the warm start unless a drop-in relaxes its
  sandbox.
- The root must be a plain partition or disk with `/usr` on it.
- `memory` must hold the files of the image, which are not compressed there,
  and what the standby services use. `kmorph image` prints their size.
- The image carries no extended attributes, so a program that relies on file
  capabilities has none until it runs from the disk.

The image is a snapshot of the files it copied, which it records in
`successor.img.files`; `kmorph arm` rebuilds it when one of them changes,
and `kmorph status` says which.

### Serving before the takeover

The standby services can share the machine's addresses with the
predecessor, so that they take new connections before the takeover. For
each interface in `standby_interfaces` the successor
gets a virtio-net link, `kmorph-<interface>`, with that interface's
addresses, and the predecessor's `mk_vnet` hands it every packet no socket
of the predecessor owns. The two kernels take local ports from disjoint
ranges until the takeover.

`kmorph-upgrade.service` sends every new connection to the successor,
lets the predecessor's pending ones be accepted, then stops the `standby`
units here, along with the socket units that activate them. Meanwhile no
service of the predecessor gets new connections on these interfaces, ssh
included. A connection still here at the takeover is
cut, while one in the successor only stalls through it, so
`kmorph upgrade` first waits for the connections the units leave open,
such as sshd's sessions, on the ports that listened at the drain and that
nothing here listens on any more; `kmorph status` counts them meanwhile.
The connection `kmorph upgrade` itself was started over is not waited
for. Nothing in kmorph bounds the wait: `kmorph-upgrade.service` gives up
after its `TimeoutStartSec`, 5 minutes unless a drop-in says otherwise,
and `kmorph upgrade` run by hand stops at `^C`. Either aborts the
upgrade, and the units serve here again.

When the predecessor's kernel cannot steer, the services wait for the
takeover as above. `kmorph status` says which.

## Network identity

The machine is reachable again only once the adopted NICs have their
addresses back, and waiting for the disk's network manager to start, and
for DHCP, takes seconds. kmorph therefore records the name, MAC, MTU,
addresses with their remaining lease lifetimes, and routes of every PCI
network interface it does not hand to the successor. Right after adopting
the devices, before it even adopts the memory, kmorphd puts them back on
the same PCI functions over rtnetlink, without duplicate address
detection: the addresses were the machine's a moment ago. The MAC does not
change, so neighbours need no gratuitous ARP. A lease that ran out in
between is not restored.

A NIC in `devices` is the successor's own, with addresses of its own. It
runs on through the takeover, unless the successor takes over an IOMMU:
the NIC then loses its driver for a moment and comes back as a new
interface. kmorphd notes the successor's interfaces right before the
fence, and puts back those that did not run on.

A crash leaves no time to send the record, so it has to be in the
successor beforehand and current. `kmorph arm` forwards it beside the
config, and `kmorph watch` sends it again whenever an interface, address or
route changes, a DHCP renewal included. `kmorph.service` runs `kmorph
watch` once it armed; without the service, run it after `kmorph arm`.
`kmorph upgrade` sends it once more right before the handover.

The network manager on the disk then starts with the interfaces already
configured, and has to configure them as on any boot to take their leases
over; a DHCP server hands the same client the same address, so the address
never goes away. systemd-networkd does that by default. NetworkManager
instead leaves configured interfaces alone as external ones and renews no
lease on them, unless it knows the connection behind each, which it keeps
in `/run`. `kmorph-nm-handback.service`, enabled on a NetworkManager host,
runs before it only when kmorphd restored interfaces
(`/run/kmorph/network-restored`) and names, for each DHCP interface, the
one profile in `/etc/NetworkManager/system-connections` or
`/usr/lib/NetworkManager/system-connections` that brings it up:
NetworkManager then takes the interface over as after a restart of its
own, without touching its addresses, and renews the lease. An interface
with no single such profile gets `keep-configuration=no` instead, which
renews the lease too but takes the addresses off for a moment.

A physical NIC still renegotiates its link after the reset that
`reset_devices` gives it, which can take a second or more.

## Files that outlive the kernel

A takeover restarts user space, and what a program kept in memory goes with
the kernel that held it: anonymous memory, the page cache, a tmpfs. A file
in [DAXFS](https://github.com/multikernel/daxfs) does not. DAXFS keeps a
whole filesystem, names, sizes and data, inside one region of physical
memory, in a format any kernel that maps the region reads the same way. It
is the same filesystem to the successor as it was to the predecessor, with
nothing copied and nothing to rebuild. kmorph makes sure the region is
still there and has it mounted again; what the files are, a cache, a
dataset or a guest's memory, is the operator's business.

The region has to be outside the kernel's RAM. The multikernel heap hands
out such memory from the pool. A pool that `kmorph arm` creates holds what
the successor needs and no more, so create the pool with room for the
filesystem before the first arm; kmorph uses a pool that exists. Then:

```
# mkdaxfs -E -H /dev/dma_heap/multikernel -s 16G -m /var/lib/store
# systemctl enable kmorph-mount
# systemctl restart kmorph                    # arm again, now with the mount
```

A DAXFS mounted with `phys=` on a range reserved at boot is kept the same
way and needs no room in the pool.

`kmorph arm` reads the mount table and names every DAXFS it can keep on the
successor's command line, one word each:

```
kmorph.daxfs=/var/lib/store:rw,phys=0xfb9042000,size=17179869184
```

The command line is fixed when the successor is armed, so a DAXFS mounted
later is kept only from the next `kmorph arm` on.

At a takeover, on a crash as on an upgrade:

- kmorphd adopts none of the regions named on its command line, whatever
  the predecessor's memory map says, and writes none of them to the dump.
- `kmorph-mount.service`, on the disk's root and before the local
  filesystems are up, mounts each filesystem at its old mount point. One that is mounted already is left alone.
- the successor's mount shows the same address, so the next `kmorph arm`
  names it again, generation after generation. A filesystem unmounted in
  between is not named again.

A program that wants its state back opens the same path. It has to bring
the file to a state worth finding first: before an upgrade it has the time,
after a crash the file is as the crash left it.

`daxfs` in the config says which ones: every DAXFS mounted, which is the
default, none, or the ones at the mount points it lists. `kmorph arm` fails
when a filesystem named there cannot be kept. Of the ones it finds by
itself, it warns of every DAXFS it does not keep, and of one that costs
RAM:

- one mounted from a dma-buf whose address the mount table does not show:
  a buffer scattered over memory, or a daxfs too old to show it. Such a
  mount is still kept when it is the only one of its size and a single
  buffer of the multikernel heap has that size;
- one whose mount point contains a blank, a colon, a quote or a backslash,
  which does not fit in a command line word;
- one whose region lies in the predecessor's RAM: it is kept, but the
  machine has that much less RAM from the takeover on, and more if the
  region is not aligned to the memory granule.

## Successor console

When `console` names a serial line, `kmorph arm` reads the UART behind it
from sysfs and adds an earlycon for it to the successor's command line,
with `keep_bootcon`, for example
`earlycon=pl011,mmio32,0x9000000,115200 keep_bootcon` for a `ttyAMA0` or
`earlycon=uart8250,io,0x3f8,115200 keep_bootcon` for a legacy `ttyS0`.
earlycon writes to the UART's registers directly, so the successor's
kernel messages reach the line before and after the takeover without
a driver or an interrupt. An early console already in `cmdline`, an
`earlycon=` or an `earlyprintk=`, is left as it is. A successor whose
UART has no driver, and so no tty, hands on the earlycon it booted with
when it arms the next one. `kmorph arm` refuses a line with no UART
behind it, such as an unused `ttyS` placeholder.

When `console` is `tty0`, the successor draws its console on the screen
this kernel's console is seen on, a BMC's remote KVM included. `kmorph arm`
reads where the display controller scans its picture out from, and its
size and layout, from `/sys/class/graphics/fb0`, and hands it to the
successor as a `simple-framebuffer` node under `/chosen`, with
`console=tty0` on its command line. The successor's own text console then
writes to that memory with no driver for the display controller. Its
messages appear once its framebuffer driver is up, a second or so into
its boot, and both kernels draw on the screen until the takeover. The
screen stands still for the fence, while the successor finds the machine's
PCI devices, and shows new messages again after it. kmorph places the
picture of a screen a successor was itself handed this way and of the
ASPEED BMC display (`ast`); for other display drivers `kmorph arm`
refuses `tty0`. A screen takes no `console_login`.

With `console_login` set as well, kmorphd puts the login program on the
line after the takeover, so the serial console that showed the
predecessor now shows the successor's shell. A spawn's kernel registers
no legacy serial ports, which are its host's, so the successor's tty is an
empty slot until then: kmorphd takes the UART's I/O port from the early
console on the successor's command line, fills the slot with it, and
drives the line by polling, since the successor has no interrupt routing
for it. A login therefore needs an 8250 UART at an I/O port, and an early
console in `cmdline` must name that port, e.g. `earlyprintk=serial,ttyS1`.

Do not use `console=mktty0` in `cmdline`: that console forwards messages
to the predecessor and, once the predecessor is dead, floods the successor
with its own failure reports.

On the serial console the whole event is one continuous stream: the
predecessor's messages, the successor's boot lines interleaved once armed,
the panic, the takeover, and the successor's login prompt.

## Crash dumps

With `dump` set, the takeover leaves the predecessor's memory unclaimed,
and the machine comes back up on the successor's own memory.
`kmorph-dump.service`, which `kmorph.service` starts once the local file
systems are mounted, then writes that memory to the file and adopts it.
The machine is in service while the dump is written. The next successor is
armed only after it, since it is loaded into memory the dump has yet to
copy.

The file is an ELF core in the format of kdump's
`/proc/vmcore`: one segment per memory range, the registers of every CPU at
the moment it stopped, and the crashed kernel's VMCOREINFO, so `crash` and
`makedumpfile` read it directly. Open it with the predecessor's vmlinux:

```
crash /boot/vmlinux /var/crash/predecessor.vmcore
crash> log
crash> bt -a
```

It is the size of the memory the successor took over, sparse where pages
were zero. To shrink it, filter and compress it afterwards; the embedded
VMCOREINFO lets makedumpfile do that without the vmlinux:

```
makedumpfile -c -d 31 predecessor.vmcore predecessor.small
```

The successor reads the memory through `/dev/mem`. `kmorph arm` boots it
with `iomem=relaxed`, so that `IO_STRICT_DEVMEM` does not get in the way,
and the successor must not be booted locked down. If the dump fails, the
memory stays unclaimed and readable rather than being destroyed, and the
next successor is armed all the same. An upgrade writes no dump.

## What happens at a takeover

1. **Detection.** Probes time out `probe_timeouts` times in a row; with the
   defaults that is half a second. On an upgrade, the predecessor's
   handover request takes the place of the silence.
2. **Fence.** The successor kernel stops every CPU it does not own and
   confirms each one stopped. A CPU that never stops fails the fence, which
   is retried up to `fence_retries` times; the takeover never proceeds with
   a CPU possibly still running the dead kernel.
3. **Devices.** Every PCI function the predecessor described in the host
   tree at arm time that the successor does not already own, bridges aside,
   is adopted in a transaction of its own, so one that cannot be taken
   holds up neither the others nor the takeover. On x86 the successor's
   kernel has started ACPI as part of the fence, and found every function
   behind the bridge it really is behind; one the successor was given to
   begin with moves there too, and its driver starts anew. On arm64 the
   kernel puts each on a root bus of its own and reaches its config space
   through the bus's ECAM window. kmorphd holds drivers off the bus from
   before the fence. With `reset_devices` it resets the functions all at
   once through sysfs and clears Bus Master Enable on any it cannot reset,
   so that whatever DMA the predecessor left running stops before its
   memory is hot-added; only then are drivers probed, each meeting a clean
   device.
4. **IOMMUs.** On x86 the kernel takes the IOMMUs over in the fence, once
   it has stopped the DMA of every function; if it cannot, no driver gets a
   device, and the kernel log says why. On an arm64 machine whose IOMMUs
   still translate DMA through the dead host's page tables, kmorphd clears
   Bus Master Enable even without `reset_devices`. Once every function is
   taken and quiet, it claims each unit described in the host tree: the
   successor's kernel switches the unit to tables of its own, with identity
   entries for its devices, and to the
   interrupt remapping it already kept in step with the host's. A function
   left untaken or live keeps the unit the dead host's. Unless every unit
   is claimed, no driver is probed for the adopted devices, as their
   interrupts would still be remapped by the dead host's tables, and the
   takeover goes on with the devices the successor already had.
5. **Network.** kmorphd restores the [network identity](#network-identity)
   on the adopted NICs.
6. **CPUs and memory.** The successor computes what is takeable, the
   machine's RAM minus its own minus the kernel's control regions minus
   the [DAXFS regions it is to keep](#files-that-outlive-the-kernel), and
   every CPU it does not own, and claims it in one transaction. Fenced CPUs
   are woken; memory is hot-added in units of the `memory-granule` the
   kernel publishes in its multikernel device tree, 4 MB on x86, or in
   whole memory blocks, 128 MB on x86, from a kernel that does not.
   A predecessor killed by a hardware error may name what the error
   condemns, which the successor's kernel then shows in its device tree as
   `chosen/multikernel,faults`. CPUs named there stay parked and are not
   claimed.
7. **Dump and reclaim.** With `dump` set, memory is held back until
   `kmorph-dump.service` has written it to the dump file from the
   machine's root, then reclaimed.
8. **Console.** With `console_login` set, the login program is started on
   the serial line.

### What the successor ends up with

Every CPU, and all memory that forms whole memory granules. The granules
that contain the first megabyte, the top of RAM, the successor's own memory
or one of the kernel's control regions cannot be hot-added and stay
unclaimed; at 4 MB that is a few megabytes around each, at whole memory
blocks on a 2 GB machine about 500 MB. Unclaimed memory remains readable
through `/dev/mem`.

The successor keeps the devices it was armed with and gains every other PCI
function of the machine but the bridges. Each sits on a root bus of its own
with nothing of the bridges above it, so the successor has no secondary bus
reset, hotplug or AER for it. A device the machine gained after
`kmorph arm` is not in the host tree and stays as the crash left it.

### The next generation

Takeover is one-shot: afterwards the successor is the machine's kernel, and
is itself unprotected until a new successor is armed from it. `kmorph arm`
works there as on the first kernel; a kernel that took over booted from a
host tree rather than from ACPI, so arm describes the machine from that
host tree.

The memory a successor adopts becomes its kernel's own, and kernel memory
cannot be hot-removed once a page of it is pinned. So kmorphd keeps the
next successor's pool out of the adoption: as much memory as `memory` names
plus one granule, from the top of the largest adoptable range, recorded in
`/run/kmorph/pool-memory`. The next `kmorph arm` builds its pool from that
range, and every generation starts out as the first one did.

A kernel that took over runs on a part of the machine only: not on the
pool it booted in, nor on the pools of the kernels before it. So the host
tree it hands on lists the machine's RAM as it was handed it, not the RAM
it runs on, and its successor takes what no kernel uses any more along with
the rest. A pool a dead kernel ran in is whole again two takeovers later,
which is what keeps a machine from running out of room for the next one:
it needs room for three pools beside the first.

## How it works

Everything novel is in the kernel. kmorph is orchestration over the
kernel's multikernel interfaces: the `/sys/fs/multikernel` filesystem for
the pool and instances, `kexec_file_load()` and the instance descriptor it
returns to load, boot, halt and fence, and vsock for liveness and requests.

### Arming

`kmorph arm` runs three kernel operations on the predecessor:

1. **Create.** An overlay transaction written to
   `/sys/fs/multikernel/overlays/new` creates the instance with the
   successor's CPUs, memory and devices. The same transaction carries the
   host tree, a `chosen { multikernel,host-tree { ... } }` node naming every
   CPU on the machine, from the ACPI MADT, the firmware device tree or the
   kernel's own host tree, the machine's RAM, which is the RAM map from
   `/proc/iomem` with the pool, or the list in the kernel's own host tree,
   and the PCI inventory from sysfs. On arm64 it also describes the SMMUv3s
   and ITSes behind the PCI devices, from the ACPI IORT and MADT or the
   device tree this kernel booted from; on x86 the successor's kernel reads
   the firmware's tables itself. With `dump` set, the tree also carries a
   `vmcore` node with where the kernel keeps its vmcoreinfo, its per-CPU crash note
   buffers and its direct map; the node also tells the predecessor kernel
   to save each CPU's registers when it stops, so the dump carries them.
   When the machine has no pool yet, a baseline written to
   `/sys/fs/multikernel/device_tree` creates one first.
2. **Load.** `kexec_file_load()` in multikernel mode loads the kernel and
   the initramfs for that instance. The initramfs is the image with the
   config and the network identity appended, assembled in memory; nothing
   on disk is changed.
3. **Start.** `KEXEC_MK_IOC_START` on the instance descriptor that the
   load returned boots it. At that moment
   the predecessor kernel writes the successor's boot device tree: the host
   tree goes into the successor's `/chosen` as it was given, and beside it
   the kernel adds what only it knows, the control regions the successor
   must never treat as free memory (`multikernel,reserved-memory`), and the
   park slot where fenced CPUs will wait.

The successor kernel registers every CPU named in the host tree at boot,
because a CPU can only be fenced or hot-added if it was enumerated then.
Everything the successor will need is therefore fixed before it boots; only
the network identity is refreshed at runtime.

### Watching

kmorphd probes the predecessor with a vsock `connect()` to CID 0 on a port
nobody listens on. A live predecessor kernel answers RST by itself, with no
user space involved, which the successor sees as `ECONNRESET`. Silence, a
probe still unanswered when the next one is due, is the only evidence of
death, and only `probe_timeouts` of them in a row; a probe the kernel
refuses at once because the host stopped answering counts as one. A slow
predecessor is therefore never mistaken for a dead one.

kmorphd also listens on vsock for the predecessor's requests: `status`,
the network identity, and the handover of `kmorph upgrade`.

### Takeover

From the successor's point of view the machine splits in two: what it
owns, tracked by its own accounting, and everything else, which after the
fence is one bag it absorbs regardless of how the predecessor had divided
it.

1. **Fence.** `KEXEC_MK_IOC_HALT` with `KEXEC_MK_HALT_FORCE` on the
   descriptor of instance 0, the predecessor. The kernel allows it only to
   a spawn that was armed with a host tree. The successor kernel stops
   every CPU it does not own, by NMI and INIT on x86 and by a stop IPI and
   PSCI on arm64, and confirms each target stopped; it returns an error
   rather than a partial fence.
2. **Adopt.** kmorphd reads the host tree and the reserved regions back
   from its own `/proc/device-tree`, subtracts its own RAM from the
   machine's, subtracts the reserved regions and the next pool, rounds to
   whole granules, and applies overlays against its own instance node with
   `device-add`, `iommu-add`, `cpu-add` and `memory-add` items. The kernel
   wakes fenced CPUs through the predecessor's park slot and hot-adds the
   memory.
3. **Reap.** With a dump configured, memory is held back from that overlay
   and recorded in `/run/kmorph/dump-pending`. `kmorph-dump.service` writes
   it as a vmcore through `/dev/mem`, then adopts it with an overlay of its
   own.

### The daemon's states

```
ARMED ── timeout ──▶ SUSPECT ── ECONNRESET ──▶ ARMED
  │                     │
  │ handover            ├─ probe_timeouts in a row
  ▼                     ▼
  └────────────────▶ FENCING ── lost CPU ──▶ FENCE_FAILED ──(retry)──▶ FENCING
                        │
                        ▼
                     FENCED ── devices, adopt ──▶ TAKEN_OVER
```

Every transition is logged and written to `/run/kmorph/state`. Retries come
at the pace of the probes, `probe_interval` apart. The fence is idempotent and
retried a bounded number of times; a failed adoption is retried without end,
at growing intervals. Devices are tried once.

## Limitations

- No automatic re-arming after a takeover, except through `kmorph.service`
  on a distro.
- On arm64 the successor has no secondary bus reset for an adopted device,
  only FLR and power state resets; a function with neither is only quiesced.
- Memory is adopted in whole granules; the slivers around the successor's
  own memory and the control regions stay unclaimed.
- The dump is not filtered; makedumpfile can shrink it afterwards.
