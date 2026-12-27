# Writing an app for aember (the container contract)

What a container can rely on when aember runs it, and what it must not do.
The package format is [aember-format.md](aember-format.md); the board files
are in [configuration.md](configuration.md). aember-build-helper writes all
of this from one `aember-container.json`, and aember-monitor, aember-stats,
aember-clock, aember-auth and aember-fleet's agent are working examples.

## The package

A `<name>.aember`: `image.squashfs` (the root file system),
`config.json` (how containerd starts it) and `lxc.container.conf` (LXC
settings), signed. A board lists it in `containers.json`; aember-containerd
installs it from `/var/lib/aember/packages/` and starts it.

- **Signed** with a key in the board's `/etc/aember/keys/*.pub`; unsigned
  packages only on boards with `"allow_unsigned": true` (development).
- **lxc.container.conf may not reach the host**: no `lxc.hook.*` (commands
  run on the host as root) and no `lxc.include`. containerd refuses to
  install an unsigned package that has them; use `host_dirs` instead.

## The root file system

- Mounted read-only (SquashFS) under an overlay whose writable layer is a
  tmpfs: **every write is lost when the container stops**. Keep data in a
  bind-mounted host directory (below).
- `/tmp` is a tmpfs. `/proc`, `/sys`, `/dev` come from LXC.
- The image needs the mount points aember mounts over (`proc`, `sys`,
  `dev`, `tmp`, `run`, `host-logs`); aember-build-helper adds them.
- Libraries come from the aember SDK's sysroot (glibc or musl, the same
  versions as the device); aember-build-helper copies what the program's
  ELF files need.

## Starting, stopping, restarting

- `command` runs as the container's init, under aember's init wrapper
  (`"init": true`, the default): zombies are reaped and SIGTERM, SIGINT and
  SIGHUP are passed on. Without the wrapper, the app is PID 1 in its
  namespace and the kernel drops signals it has no handler for.
- **Stop**: SIGTERM, then SIGKILL after `stop_timeout` seconds (default 10).
  Save state and exit on SIGTERM.
- **Restart**: `restart_policy` `no` / `on-failure` / `always`,
  `restart_delay`, `max_restart_attempts` (a run of 60 s resets the count).
  containerd can't see the exit status: every exit it didn't ask for is a
  failure.
- **Order**: `dependencies` (containers) and `services` (e.g.
  `aember-netd` for the network at start) in the board's `containers.json`
  entry; aember-build-helper writes that entry too.
- **Output**: with `console_log` the app's stdout/stderr are kept in the
  container's LXC console log on the device; the host's `/var/log` is at `/host-logs` (read it, e.g.
  `/host-logs/aember-status.json`, the state of every service and
  container).

## Network

`"network"`: `host` (aember's network namespace: the device's interfaces,
DNS from aember-netd's `/etc/resolv.conf`, bind it read-only), `isolated`
(loopback only) or a bridge from `containers.json` (a veth pair; aember does
no NAT).

## Keeping data, sharing sockets

- **`host_dirs`** in `config.json`: host directories containerd creates
  before each start (paths under `/run/` or `/var/lib/`, an optional octal
  `mode`), the host side of the container's bind mounts:

  ```json
  "host_dirs": ["/run/my-app", {"path": "/var/lib/my-app", "mode": "0700"}]
  ```

  with `lxc.mount.entry = /var/lib/my-app var/lib/my-app none bind,create=dir 0 0`.
- `/var/lib/<name>` is on the data partition: kept across container and
  system updates. `/run` is a tmpfs: gone at reboot.
- What aember's own containers and services offer (bind the directory in,
  read-only where you only read):

  | Directory | What | From |
  |---|---|---|
  | `/run/aember-stats/stats.sock` | one JSON line a second: CPU, memory, temperatures, network, containers (`version` 1) | aember-stats |
  | `/run/aember-auth/auth.sock` | the device's identity, requests to the fleet server | aember-auth |
  | `/run/aember-containerd/control.sock` | list, start, stop, restart, install, rollback containers (configuration.md) | aember-containerd |
  | `/run/aember-updated/` | A/B system updates (system-updates.md) | aember-updated |
  | `/run/wpa_supplicant/<if>` | Wi-Fi control socket (the `wifi` package) | wpa_supplicant |

  Any container given containerd's control socket controls all
  containers: give it only to what needs it (aember-fleet's agent).

## Devices

`devices` binds device nodes in (always optional: a board without them
still starts the container), `device_allow` opens them in the cgroup:

```json
"devices": ["/dev/fb0", "/dev/tty0", "/dev/input"],
"device_allow": ["c 29:* rwm", "c 4:0 rwm", "c 13:* rwm"]
```

A UI on the framebuffer binds `/dev/fb0` and `/dev/tty0` (Qt's linuxfb then
switches the console to graphics mode); touch and keys come from
`/dev/input` (linuxfb's evdev handlers: no libinput needed).

## What a container may not do

Every container runs with `lxc.no_new_privs = 1` (setuid binaries gain
nothing). From aember-resources v0.1.18, LXC has seccomp and libcap, and the
board ships a default seccomp profile, `/etc/aember/seccomp/default`
(LXC's format 2, a denylist for every architecture). A package uses it with
`lxc.seccomp.profile = /etc/aember/seccomp/default` (aember-build-helper
writes that line). It refuses what an appliance's app has no business doing,
since the board owns these:

- loading kernel code or modules: `kexec_*`, `init_module`, `finit_module`,
  `delete_module`, `bpf`;
- setting the clock (a host service does it: BusyBox `ntpd`, doc/packages.md): `settimeofday`,
  `clock_settime`, `clock_adjtime`, `adjtimex`;
- `swapon`/`swapoff`, `acct`, `open_by_handle_at` (a way out of a bind
  mount), `perf_event_open`, `userfaultfd`;
- the kernel keyring (`keyctl`, `add_key`, `request_key`) answers ENOSYS,
  so libraries fall back the way they do in Docker.

The other calls fail with EPERM. An app that needs one of them can leave the
line out, or point it at its own profile on the board.

## Updates

A new version is a new signed package. Dropped into
`/var/lib/aember/packages/` (or delivered by aember-fleet), containerd
stops the container, installs the package, keeps the old version as
`<name>.prev` and starts the new one; `rollback` swaps back. The package's
`/var/lib/<name>` data stays, so keep your data format readable by the
previous version or migrate it carefully.

## Licences

aember-build-helper writes `/usr/share/licenses/<name>/NOTICES.gz` into the
image for the libraries it finds (C library, libstdc++, Qt, OpenSSL, …);
name compiled-in libraries in the manifest's `notices`.

## Trying an app in QEMU without an aember checkout

Every release's `aember-app-<arch>-<type>-v<V>.tar.gz` is a bootable
image: `kernel`, `aember-initramfs.cpio.gz`, `aember-rootfs.img` and
`qemu.json` (from v0.15.0), the QEMU command for that architecture:

```json
{"format": 1,
 "window":   ["qemu-system-x86_64", "...", "-kernel", "{kernel}", "..."],
 "headless": ["...", "-display", "none", "-serial", "stdio", "-monitor", "none"],
 "ready": "Aember Init run loop started",
 "container_running": "Container '{name}': running"}
```

Replace `{kernel}`, `{initrd}`, `{rootfs}` with the files' paths. To add
an app: copy the rootfs image, put the `.aember` into
`/var/lib/aember/packages/` (on an A/B disk the data partition
`aember-data` is `/var/lib`), add its `containers.json` entry
(`/etc/aember/containers.json` on `aember-a`) and, for an unsigned
development build, `"allow_unsigned": true` there. containerd installs it
at boot; the console then shows `container_running`. aember-build-helper's
`run.py qemu` does exactly this.
