# aember

**aember is a small, robust PID 1 for container appliances.** It boots an
embedded Linux system from the initramfs to the real root filesystem,
supervises your programs and LXC containers, updates itself with rollback,
and keeps the device alive. In C++23, without systemd, without a shell
script in the boot path.

Website: **<https://ajdariarian94.github.io/aember-website/>** (features,
install, a demo of real recorded sessions).

```
kernel ─► initramfs /init = aember        mounts, modules, picks the root (A/B slot)
        ─► aember --root (PID 1)          reaping, signals, watchdog, status
             └─ services from /etc/aember/services.json
                  ├─ aember-netd          interfaces, DHCP, DNS, connectivity
                  ├─ aember-containerd    LXC containers from containers.json
                  ├─ aember-updated       system updates on A/B slots
                  └─ your own programs
```

- **PID 1 never dies:** every init phase is guarded; a crashing service
  never takes the system down, and a hung PID 1 lets the hardware watchdog
  reset the board.
- **Services are separate programs** a board lists or leaves out; only the
  listed ones are packed into the image.
- **Containers** are signed `.aember` packages (SquashFS + config),
  started in dependency order, restarted by policy, updated with rollback.
- **System updates** write the whole system to the other A/B slot and boot
  it on trial; a system that doesn't come up healthy is rolled back by the
  initramfs ([doc/system-updates.md](doc/system-updates.md)).
- **Debug shell:** press `d` on the console at any time.

Targets: x86-64, aarch64, ARMv7-A and RISC-V 64, each with glibc or musl.
Runs in QEMU, on PCs (USB stick, UEFI) and the Raspberry Pi 4 (SD card);
the kernel, BusyBox, LXC and the SDKs come prebuilt from
[aember-resources](https://github.com/ajdariarian94/aember-resources).

## Quick start

New to aember? [doc/tutorial.md](doc/tutorial.md) goes from nothing to
your own app on a Raspberry Pi, updated over the air, in an afternoon.

You need Linux (or WSL2) with Docker and VS Code with Dev Containers
(`./tools/scripts/prerequisites.sh` checks the host). Open the repository
in the dev container (it pulls `ghcr.io/ajdariarian94/aember-dev:latest`);
every command runs there:

```sh
aember app build                             # first run downloads everything
aember app pack                              # kernel, initramfs, disk image
aember app launch --headless --timeout 60    # boot it in QEMU
aember app launch --chroot --timeout 60      # or as PID 1 without a VM
```

A device for a fleet, with no apps yet: `tools/fleet-device.sh` builds the OS
with only the fleet connection and boots it (any terminal with Docker;
start [aember-fleet](https://github.com/ajdariarian94/aember-fleet)'s
`tools/dev-server.sh up` first). Claim it on the server's page and install
its containers from there.

Other targets: `--architecture aarch64-poky-linux` (and so on) on each
command. Devices:

```sh
aember rpi image && aember rpi flash --device /dev/sdX    # Raspberry Pi 4
aember usb image && aember usb flash --device /dev/sdX    # PC (UEFI, Secure Boot off)
aember appimage                                           # aember on your Linux desktop
```

Released images are on the
[releases page](https://github.com/ajdariarian94/aember/releases) and in
Raspberry Pi Imager (`rpi-imager --repo https://github.com/ajdariarian94/aember/releases/latest/download/aember-rpi-imager.json`).

Tests: `aember test`, `aember systemtest` (QEMU), `aember fuzz`,
`aember analyze`, `aember lint`; CI runs them on every push.
`aember --help` lists every command.

## Configuration

A board is its overlay `resources/<arch>/rootfs/`:

| File | Contents |
|------|----------|
| `etc/aember/services.json` | the services to start and their dependencies |
| `etc/aember/containers.json` | the containers, their dependencies, bridges, `allow_unsigned` |
| `etc/aember/network.json` | interfaces, DNS, connectivity check |
| `etc/aember/modules.json` | kernel modules |
| `etc/aember/packages.json` | opt-in programs (SSH, ext4 tools, Wi-Fi; [doc/packages.md](doc/packages.md)) |
| `etc/aember/update.json` | A/B system updates ([doc/system-updates.md](doc/system-updates.md)) |
| `etc/aember/keys/*.pub` | keys whose signatures the device trusts |

Every key and default: [doc/configuration.md](doc/configuration.md).
Writing an app (a container) for aember: [doc/app-contract.md](doc/app-contract.md).

## Related repositories

- [aember-build-helper](https://github.com/ajdariarian94/aember-build-helper):
  pack your application as an aember container.
- [aember-fleet](https://github.com/ajdariarian94/aember-fleet) and
  [aember-auth](https://github.com/ajdariarian94/aember-auth): keep a fleet
  of devices (containers and system) at the versions you assign.
- [aember-stats](https://github.com/ajdariarian94/aember-stats) and
  [aember-monitor](https://github.com/ajdariarian94/aember-monitor): a
  status display on the device's screen.
- [aember-website](https://github.com/ajdariarian94/aember-website).

## Documentation

[doc/](doc/) (configuration, packages, system updates, the `.aember`
format, performance, licensing), [services/README.md](services/README.md)
(writing a service), and [AGENTS.md](AGENTS.md) for contributors.

## Licence

aember is under the Aember License ([LICENSE](LICENSE)): free for
personal, educational and evaluation use, a commercial licence for
everything else. The third-party software on a device, its licences and the
source offer: [doc/licensing/](doc/licensing/) (on a device:
`zcat /usr/share/licenses/aember/NOTICES.gz`).
