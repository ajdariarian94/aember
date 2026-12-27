# Your first aember appliance in an afternoon

From nothing to your own app running on aember, in QEMU and then on a
Raspberry Pi 4, updated over the air. Each step links to the full
reference.

## 0. What you need

Linux or WSL2 with Docker, and VS Code with Dev Containers
(`./tools/scripts/prerequisites.sh` checks the host). About 10 GB of disk
for the SDK and images.

## 1. Boot aember (15 min)

Open this repository in its dev container; every command runs there.

```sh
aember app build
aember app pack
aember app launch          # QEMU in a window (close it to stop)
```

You see the kernel, aember as PID 1 starting its services
(`aember-netd`, `aember-containerd`), then the two example containers:
`aember-stats` and `aember-monitor`, which draws the status screen. Press
`d` on the console for a debug shell; `exit` leaves it.

No dev container at hand? The AppImage (`aember appimage`, or the release
asset) runs the same system on a Linux desktop, isolated in namespaces.

## 2. Pack your app as a container (30 min)

An app is an LXC container in a signed `.aember` package
([doc/app-contract.md](app-contract.md): what it may expect from the
device). In your app's repository:

```sh
git submodule add https://github.com/ajdariarian94/aember-build-helper tools/aember-build-helper
tools/aember-build-helper/aember-cli/run.py init     # writes aember-container.json
```

The quickest root file system is a Dockerfile:

```dockerfile
FROM alpine:3.20
COPY hello.sh /usr/local/bin/hello
CMD ["/usr/local/bin/hello"]
```

```json
{ "name": "hello", "rootfs": { "dockerfile": "Dockerfile", "context": "." },
  "network": "host", "restart_policy": "always" }
```

```sh
tools/aember-build-helper/aember-cli/run.py build    # → aember-out/hello/hello.aember
```

A C++ app builds with aember's SDK instead (no base image; the libraries
it needs come from the SDK's sysroot): see the build helper's
`examples/hello-cmake` and its README.

## 3. Run it in aember (15 min)

Put it into the board's overlay and boot:

```sh
tools/aember-build-helper/aember-cli/run.py install ../aember
cd ../aember && aember app pack && aember app launch
```

containerd installs the package at boot and starts it; its output is in
`/var/log/aember-container-hello.log` on the device. Kill it from the
debug shell and watch it restart (`restart_policy`).

C++ repositories that use the build helper's shared CLI can skip the
aember checkout: `aember-cli/run.py qemu` boots a released aember image
with the app added (`--check` for CI).

## 4. Put it on a Raspberry Pi 4 (30 min)

```sh
aember app build --architecture aarch64-poky-linux
aember app pack --architecture aarch64-poky-linux
aember rpi image && aember rpi flash --device /dev/sdX
```

(Build your container with `-a aarch64-poky-linux` first.) Pull the plug
at any moment: the root file system is read-only and the app's data lives
on its own partition, so it always comes back.

## 5. Update it over the air (1 h)

Sign your packages (the build helper's README, "Signing") and run
[aember-fleet](https://github.com/ajdariarian94/aember-fleet): the device
enrolls with aember-auth, the server assigns versions, the device
installs them and rolls back one that doesn't start. The whole system
updates the same way, A/B with automatic rollback
([doc/system-updates.md](system-updates.md)).

## A complete example

[aember-clock](https://github.com/ajdariarian94/aember-clock) is a real
device built this way: a Qt touch alarm clock (time, weather, alarm, Wi-Fi
setup) on a Pi Zero 2 W with a 5" screen, its 3D-printed case, parts list,
wiring and a QEMU demo (`aember demo`).
