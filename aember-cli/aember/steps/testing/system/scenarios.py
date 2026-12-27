"""
The system-test scenarios (`aember systemtest`). Each one boots the packed
image in its own QEMU (`-snapshot`: nothing it does stays) and checks one
behaviour of the whole system.

Adding a scenario: write a function taking a `System`, decorate it with
`@scenario("name", "what it shows")`, boot with `system.boot()` and assert
through the `Vm` (vm.py): console patterns, commands in the debug shell,
the status file. Raise `vm.fail("...")` (or let a `Vm` wait time out) for a
failure. `extra_args` adds QEMU arguments and `append` kernel arguments.

Scenarios of other repositories (a container's own end-to-end test, e.g.
aember-fleet's) live there and are loaded with `aember systemtest
--scenarios <file.py>`; they register the same way. Their inputs (built
containers, a server image) come in with `--input name=value`
(`system.input(name)`), and `system.image_with_containers()` gives them a
copy of the packed image with their containers and files in it.
"""

from __future__ import annotations

import contextlib
import os
import json
import logging
import shutil
import subprocess
from collections.abc import Callable, Iterator, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path

from aember.config.resources import KERNEL_ENV
from aember.steps.launching.launch import QemuProfile
from aember.steps.packaging.rootfs import run_guestfish, tar_in_commands
from aember.steps.packaging.system import is_ab_disk
from aember.steps.testing.system.vm import PROMPT, READY, Vm, vm_command
from aember.utils import aember_package, ed25519, system_image

log = logging.getLogger("aember.systemtest")

# Where packages wait to be installed (containerd installs them at its
# start) and where they are installed.
PACKAGES_DIR = Path("var/lib/aember/packages")
INSTALL_DIR = Path("var/lib/aember")
CONTAINERS_JSON = "etc/aember/containers.json"
# On an A/B disk (doc/system-updates.md) var/lib is the data partition.
SYSTEM_PARTITION = "/dev/sda1"
DATA_PARTITION = "/dev/sda3"
VAR_LIB = "/var/lib"


def partition_of(path: str, image: Path) -> tuple[str, str]:
    """(device, path on it) of @p path (absolute, in the running system) in
    @p image: var/lib is on the data partition of an A/B disk."""
    if is_ab_disk(image) and (path == VAR_LIB or path.startswith(VAR_LIB + "/")):
        return DATA_PARTITION, path[len(VAR_LIB) :] or "/"
    return SYSTEM_PARTITION, path


def debug_kernel_args() -> str:
    """With a debug kernel (AEMBER_KERNEL=kernel-debug when packing and
    testing): loglevel=5, so lockdep's and WARN()'s reports (KERN_WARNING,
    which `quiet` hides) reach the console the step checks. KASAN and BUG()
    report at KERN_ERR and show anyway."""
    variant = os.environ.get(KERNEL_ENV, "kernel")
    return "loglevel=5" if variant != "kernel" else ""


@dataclass
class System:
    """What a scenario gets: the packed system and a way to boot it."""

    profile: QemuProfile
    package_dir: Path
    log_dir: Path
    timeout_scale: float = 1.0
    kvm: bool | None = None
    name: str = "scenario"
    inputs: Mapping[str, str] = field(default_factory=dict)
    _boots: int = field(default=0, repr=False)

    @property
    def rootfs(self) -> Path:
        """The packed root file system image."""
        return self.package_dir / "aember-rootfs.img"

    def input(self, name: str) -> str:
        """The value of `--input name=value`; a scenario that needs it fails
        without it."""
        if name not in self.inputs:
            raise AssertionError(
                f"scenario {self.name} needs --input {name}=... "
                f"(given: {', '.join(self.inputs) or 'none'})"
            )
        return self.inputs[name]

    def config(self, name: str) -> dict:
        """/etc/aember/<name> as packed (services.json, containers.json):
        from the pack's overlay_root, or from the image itself (an image
        from a release has no overlay_root next to it)."""
        overlay = self.package_dir / "overlay_root"
        if overlay.is_dir():
            path = overlay / "etc" / "aember" / name
            return json.loads(path.read_text()) if path.exists() else {}
        text = self.image_file(f"/etc/aember/{name}")
        return json.loads(text) if text else {}

    def image_file(self, path: str, image: Path | None = None) -> str | None:
        """A text file from the root file system image (guestfish, read
        only); None if it isn't there."""
        image = image or self.rootfs

        device, inner = partition_of(path, image)

        def guestfish(command: str) -> str:
            script = [f"add-ro {image}", "run", f"mount-ro {device} /", command]
            return run_guestfish(script, what=f"{path} in {image}", read_only=True)

        # Two runs: a failed `cat` is an error even with guestfish's "-".
        if guestfish(f'is-file "{inner}"').strip() != "true":
            return None
        return guestfish(f'cat "{inner}"')

    def image_copy_out(self, path: str, dest: Path, image: Path | None = None) -> Path:
        """Copy file @p path out of the image (e.g. a container image to
        derive a test version from) to @p dest, which must be under the
        repository (guestfish's `docker run` sees only that)."""
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.unlink(missing_ok=True)
        device, inner = partition_of(path, image or self.rootfs)
        run_guestfish(
            [
                f"add-ro {image or self.rootfs}",
                "run",
                f"mount-ro {device} /",
                f'download "{inner}" "{dest}"',
            ],
            what=f"{path} in {image or self.rootfs}",
            read_only=True,
        )
        return dest

    def image_with(self, tree: Path, label: str) -> Path:
        """A copy of the packed image with @p tree's files put in (they
        replace what's there, owned by root): <log_dir>/<label>.img. Boot it
        with `boot(rootfs=...)`; with `snapshot=False` it keeps what a run
        writes, for a second boot of the same disk."""
        image = self.log_dir / f"{label}.img"
        image.unlink(missing_ok=True)
        # Sparse copy: the 512 MB image is mostly empty.
        subprocess.run(
            ["cp", "--sparse=always", str(self.rootfs), str(image)], check=True
        )
        tars = self.log_dir / f"{label}-tars"
        script = [f"add {image}", "run", f"mount {SYSTEM_PARTITION} /"]
        var_lib = tree / VAR_LIB.lstrip("/")
        data_tree = self.log_dir / f"{label}-data-tree"
        shutil.rmtree(data_tree, ignore_errors=True)
        if is_ab_disk(image) and var_lib.is_dir():
            # var/lib goes onto the data partition.
            shutil.move(str(var_lib), str(data_tree))
            var_lib.mkdir()
            script += tar_in_commands([tree], tars)
            script += ["umount /", f"mount {DATA_PARTITION} /"]
            script += tar_in_commands([data_tree], tars.with_name(tars.name + "-data"))
        else:
            script += tar_in_commands([tree], tars)
        script += ["umount /", "exit"]
        try:
            run_guestfish(script, what=str(image))
        finally:
            shutil.rmtree(tars, ignore_errors=True)
            shutil.rmtree(tars.with_name(tars.name + "-data"), ignore_errors=True)
        return image

    def image_with_files(self, files: Mapping[str, str | bytes], label: str) -> Path:
        """A copy of the packed image with @p files (path in the image ->
        content) put in (`image_with`)."""
        tree = self.log_dir / f"{label}-tree"
        shutil.rmtree(tree, ignore_errors=True)
        tree.mkdir(parents=True)
        for path, content in files.items():
            dst = tree / path.lstrip("/")
            dst.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(content, bytes):
                dst.write_bytes(content)
            else:
                dst.write_text(content)
        return self.image_with(tree, label)

    def image_with_containers(
        self,
        bundles: Sequence[Path],
        files: Mapping[str, str | bytes] | None = None,
        label: str | None = None,
    ) -> Path:
        """
        A copy of the packed image with more containers and files: each of
        @p bundles is a built container (aember-build-helper's
        `build/aember-out/<arch>/<name>/`: <name>.aember and container.json,
        its containers.json entry), put where containerd installs packages
        from at its start (var/lib/aember/packages/) and added to the
        image's containers.json (an entry of the same name is replaced),
        like `aember-cli/run.py install` does for a board's overlay. A
        bundle of the layout before packages (overlay/var/lib/aember/<name>/
        with the image and lxc.container.conf) is made into an unsigned
        package. @p files: path in the image -> content (configs, keys).
        Returns the image (`image_with`).
        """
        label = label or self.name
        tree = self.log_dir / f"{label}-tree"
        shutil.rmtree(tree, ignore_errors=True)
        tree.mkdir(parents=True)
        containers = self.config("containers.json") or {}
        entries = list(containers.get("containers", []))
        for bundle in bundles:
            bundle = Path(bundle)
            entry = json.loads((bundle / "container.json").read_text())
            name = entry["name"]
            target = tree / PACKAGES_DIR / f"{name}{aember_package.EXTENSION}"
            target.parent.mkdir(parents=True, exist_ok=True)
            package = bundle / f"{name}{aember_package.EXTENSION}"
            if package.is_file():
                shutil.copy2(package, target)
            else:
                old = bundle / "overlay" / INSTALL_DIR / name
                if not (old / f"{name}.squashfs").is_file():
                    raise AssertionError(f"{bundle}: no {package.name} in it")
                aember_package.write_package(
                    target,
                    aember_package.container_config(name, entry),
                    aember_package.container_lxc_config(
                        name, (old / "lxc.container.conf").read_text()
                    ),
                    old / f"{name}.squashfs",
                )
            new = {"name": name}
            if entry.get("dependencies"):
                new["dependencies"] = entry["dependencies"]
            if entry.get("services"):  # e.g. ["aember-netd"]
                new["services"] = entry["services"]
            entries = [c for c in entries if c.get("name") != name] + [new]
        containers = {"bridges": containers.get("bridges", []), **containers}
        containers["containers"] = entries
        (tree / CONTAINERS_JSON).parent.mkdir(parents=True, exist_ok=True)
        (tree / CONTAINERS_JSON).write_text(json.dumps(containers, indent=2) + "\n")
        for path, content in (files or {}).items():
            dst = tree / path.lstrip("/")
            dst.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(content, bytes):
                dst.write_bytes(content)
            else:
                dst.write_text(content)
        return self.image_with(tree, label)

    def services(self) -> list[dict]:
        """services.json's entries (name, dependencies)."""
        return self.config("services.json").get("services", [])

    def service_config(self, name: str) -> dict:
        """The config.json in a service's folder (executable, timeouts)."""
        path = f"usr/lib/aember/services/{name}/config.json"
        for tree in ("services_root", "overlay_root"):
            file = self.package_dir / tree / path
            if file.is_file():
                return json.loads(file.read_text())
        text = self.image_file(f"/{path}")
        return json.loads(text) if text else {}

    def containers(self) -> list[dict]:
        """containers.json's entries (name, dependencies)."""
        return self.config("containers.json").get("containers", [])

    def container_config(self, name: str) -> dict:
        """The config.json of an installed container (how it starts)."""
        overlay = self.package_dir / "overlay_root"
        path = f"{INSTALL_DIR}/{name}/config.json"
        if overlay.is_dir():
            file = overlay / path
            # A/B: the pack moved var/lib into data_root.
            data = self.package_dir / "data_root" / path.removeprefix("var/lib/")
            for f in (file, data):
                if f.exists():
                    return json.loads(f.read_text())
            return {}
        text = self.image_file(f"/{path}")
        return json.loads(text) if text else {}

    @contextlib.contextmanager
    def boot(
        self,
        append: str = "",
        extra_args: Sequence[str] = (),
        rootfs: Path | None = None,
        snapshot: bool = True,
    ) -> Iterator[Vm]:
        """Boot the system (@p rootfs: another image, e.g. from
        `image_with_containers`; @p snapshot False: the run's writes stay on
        it); the console goes to <log_dir>/<scenario>.log (-2, -3, ... for
        later boots in the same scenario)."""
        self._boots += 1
        suffix = "" if self._boots == 1 else f"-{self._boots}"
        cmd = vm_command(
            self.profile,
            self.package_dir,
            f"{append} {debug_kernel_args()}".strip(),
            extra_args,
            self.kvm,
            rootfs=rootfs,
            snapshot=snapshot,
        )
        with Vm(
            cmd, self.log_dir / f"{self.name}{suffix}.log", self.timeout_scale
        ) as vm:
            yield vm


@dataclass(frozen=True)
class Scenario:
    name: str
    description: str
    run: Callable[[System], None]


SCENARIOS: dict[str, Scenario] = {}


def scenario(name: str, description: str):
    def register(fn: Callable[[System], None]) -> Callable[[System], None]:
        if name in SCENARIOS:
            raise ValueError(f"system-test scenario '{name}' exists twice")
        SCENARIOS[name] = Scenario(name, description, fn)
        return fn

    return register


# ---------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------

RUNNING = "running"
# How long the whole system may take to come up (TCG on a 4-core runner is
# several times slower than KVM; --timeout-scale stretches all of these).
UP_TIMEOUT = 90


def wait_all_running(system: System, vm: Vm) -> dict[str, str]:
    """Every service in services.json and container in containers.json is
    running (per the status file)."""
    expected = [s["name"] for s in system.services()]
    expected += [c["name"] for c in system.containers()]

    def not_running() -> list[str]:
        states = vm.states()
        return [
            f"{n}={states.get(n, 'missing')}"
            for n in expected
            if states.get(n) != RUNNING
        ]

    vm.wait_until(lambda: not not_running(), UP_TIMEOUT, "all running")
    return vm.states()


def boot_timeline(status: dict) -> list[tuple[int, str, str]]:
    """(since_ms, name, state) of every entry in the status file, in the
    order they reached their state: since_ms is when PID 1 saw the last
    change, in ms since the kernel started (CLOCK_BOOTTIME)."""
    entries = status.get("services", [])
    timeline = [
        (int(e["since_ms"]), e["name"], e["state"])
        for e in entries
        if isinstance(e.get("since_ms"), int)
    ]
    return sorted(timeline)


@scenario("boot", "Init comes up; every service and container reaches running")
def boot(system: System) -> None:
    with system.boot() as vm:
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        states = wait_all_running(system, vm)
        if not states:
            raise vm.fail("the status file lists no services")
        status = vm.status()
        if "timestamp" not in status:
            raise vm.fail(f"no heartbeat timestamp in the status: {status}")
        _check_past_bugs(system, vm)
        timeline = boot_timeline(status)
        if len(timeline) != len(states):
            raise vm.fail(f"entries without since_ms in the status: {status}")
        for ms, name, state in timeline:
            log.info("[boot] %7.3f s  %s %s", ms / 1000, name, state)
        last_ms, last, _ = timeline[-1]
        log.info(
            "[boot] all %d running %.3f s after the kernel started (last: %s)",
            len(timeline),
            last_ms / 1000,
            last,
        )
        (system.log_dir / "boot-timeline.json").write_text(
            json.dumps(
                [{"since_ms": t, "name": n, "state": st} for t, n, st in timeline],
                indent=2,
            )
            + "\n"
        )


def _check_past_bugs(system: System, vm: Vm) -> None:
    """Regression checks for bugs that were fixed once, on a booted system."""
    # PID 1 brings loopback up (fad6cf7): IFF_UP is bit 0 of the flags.
    if not int(vm.sh("cat /sys/class/net/lo/flags"), 16) & 1:
        raise vm.fail("loopback is down")
    for container in system.containers():
        config = system.container_config(container["name"])
        if not config.get("command"):
            continue
        pids = vm.pids(_container_app(config))
        if not pids:
            continue
        pid = pids[0]
        # containerd's pthread_atfork: a container's init starts with no
        # signals blocked (else TERM/INT/HUP/CHLD never reach it).
        blocked = vm.sh(f"grep SigBlk /proc/{pid}/status").split()[-1]
        if int(blocked, 16):
            raise vm.fail(f"{container['name']}: init blocks signals ({blocked})")
        # A container's output never reaches the real console. Inside the
        # container /dev/console is LXC's pty, so compare device numbers:
        # majors 4 (tty, ttyS) and 5 (console) are the real terminals.
        for fd in (1, 2):
            major = vm.sh(f"stat -L -c %t /proc/{pid}/fd/{fd} 2>/dev/null || true")
            if major in ("4", "5"):
                raise vm.fail(f"{container['name']}: fd {fd} is a real terminal")


@scenario(
    "debug-shell",
    "d opens a root shell on the console; exit closes it, d again reopens it",
)
def debug_shell(system: System) -> None:
    with system.boot() as vm:
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        if (comm := vm.sh("cat /proc/1/comm")) != "aember":
            raise vm.fail(f"PID 1 is '{comm}', not aember")
        if vm.sh("id -u") != "0":
            raise vm.fail("the debug shell isn't root")
        if "services.json" not in vm.sh("ls /etc/aember").split():
            raise vm.fail("/etc/aember has no services.json")
        code, _ = vm.run("false")
        if code != 1:
            raise vm.fail(f"exit codes don't come through ({code})")
        vm.close_shell()
        vm.open_shell()
        vm.sh("true")


@scenario(
    "initramfs-shell",
    "aember.shell=initramfs: a shell before the switch to the real root; "
    "boot goes on when it exits",
)
def initramfs_shell(system: System) -> None:
    with system.boot(append="aember.shell=initramfs") as vm:
        vm.wait_for(PROMPT, UP_TIMEOUT, what="the initramfs shell's prompt")
        if "Initramfs detected" in vm.console.text:
            raise vm.fail("the shell opened after the pivot had started")
        # Still the initramfs: PID 1 is aember as /init.
        if (comm := vm.sh("cat /proc/1/comm")) != "init":
            raise vm.fail(f"PID 1 is '{comm}', not the initramfs' /init")
        vm.sh("test -d /dev && test -e /proc/cmdline")
        start = vm.console.mark()
        vm.send("exit\n")
        vm.wait_for(READY, UP_TIMEOUT, start, what="boot after the shell")
        vm.open_shell()
        if (comm := vm.sh("cat /proc/1/comm")) != "aember":
            raise vm.fail(f"PID 1 after the pivot is '{comm}'")


@scenario(
    "emergency-shell",
    "no usable root (an empty disk): the initramfs opens the emergency shell",
)
def emergency_shell(system: System) -> None:
    empty = system.log_dir / "empty-disk.img"
    with empty.open("wb") as f:
        f.truncate(64 * 1024 * 1024)
    try:
        with system.boot(rootfs=empty) as vm:
            vm.wait_for(r"Continuing in initramfs", UP_TIMEOUT, what="the failed pivot")
            vm.wait_for(PROMPT, UP_TIMEOUT, what="the emergency shell's prompt")
            # Still the initramfs' /init (aember): PID 1 didn't die.
            if (comm := vm.sh("cat /proc/1/comm")) != "init":
                raise vm.fail(f"PID 1 is '{comm}', not the initramfs' /init")
            vm.sh("test -e /proc/cmdline")
    finally:
        empty.unlink(missing_ok=True)


@scenario(
    "shell-off",
    "aember.shell=off (production): d opens no shell; the system runs",
)
def shell_off(system: System) -> None:
    with system.boot(append="aember.shell=off") as vm:
        vm.wait_ready(UP_TIMEOUT)
        vm.wait_for(r"Debug shell disabled", 5, what="'Debug shell disabled'")
        start = vm.console.mark()
        vm.send("d")
        if vm.console.wait_for(PROMPT, 5 * vm.scale, start):
            raise vm.fail("d opened a shell with aember.shell=off")


# The service killed by service-restart: restarts on failure, and its
# executable is a single process (containerd forks one per container).
KILLED_SERVICE = "aember-netd"


@scenario("service-restart", f"{KILLED_SERVICE} is killed; PID 1 starts it again")
def service_restart(system: System) -> None:
    service = next((s for s in system.services() if s["name"] == KILLED_SERVICE), None)
    if not service:
        raise AssertionError(f"{KILLED_SERVICE} isn't in services.json")
    exe = system.service_config(KILLED_SERVICE)["executable"]
    with system.boot() as vm:
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        wait_all_running(system, vm)
        old = vm.pids(exe)
        if len(old) != 1:
            raise vm.fail(f"expected one {exe}, found {old}")
        vm.sh(f"kill -9 {old[0]}")
        new = vm.wait_until(
            lambda: [p for p in vm.pids(exe) if p != old[0]],
            60,
            f"a new {KILLED_SERVICE}",
        )
        vm.wait_until(
            lambda: vm.states().get(KILLED_SERVICE) == RUNNING,
            60,
            f"{KILLED_SERVICE} running again (pid {new})",
        )


def _container_app(config: dict) -> str:
    """The text of the container's own PID 1 in `ps` (aember-init runs its
    command; see the container's config.json)."""
    return "aember-init " + " ".join(config.get("command", []))


@scenario(
    "container-restart",
    "A container's application is killed; containerd starts the container again",
)
def container_restart(system: System) -> None:
    configs = [system.container_config(c["name"]) for c in system.containers()]
    candidates = [
        c for c in configs if c.get("restart_policy") == "always" and c.get("command")
    ]
    if not candidates:
        raise AssertionError("no container with restart_policy always and a command")
    config = candidates[0]
    name, app = config["name"], _container_app(config)
    with system.boot() as vm:
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        wait_all_running(system, vm)
        old = vm.pids(app)
        if not old:
            raise vm.fail(f"no process '{app}' for {name}")
        vm.sh(f"kill -9 {old[0]}")
        vm.wait_until(
            lambda: [p for p in vm.pids(app) if p not in old],
            90,
            f"{name} started again",
        )
        vm.wait_until(
            lambda: vm.states().get(name) == RUNNING, 60, f"{name} running again"
        )


@scenario("poweroff", "kill -USR2 1: PID 1 stops everything and powers off; QEMU ends")
def poweroff(system: System) -> None:
    _shutdown(system, "-USR2", "poweroff", r"reboot: Power down")


@scenario(
    "reboot", "kill -TERM 1: PID 1 stops everything and reboots (QEMU -no-reboot ends)"
)
def reboot(system: System) -> None:
    _shutdown(system, "-TERM", "reboot", r"reboot: Restarting system")


def _shutdown(system: System, signal: str, action: str, kernel_says: str) -> None:
    with system.boot() as vm:
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        wait_all_running(system, vm)
        start = vm.console.mark()
        # Close the shell first: while it's open, PID 1 keeps its log off
        # the console. The signal comes a second later from the background.
        vm.send(f"(sleep 1; kill {signal} 1) & exit\n")
        vm.wait_for(
            rf"shutting down: {action}", 30, start, what=f"'shutting down: {action}'"
        )
        vm.wait_for(
            r"Aember Init System stopped", 60, start, what="'init stopped' (clean stop)"
        )
        vm.wait_for(kernel_says, 60, start, what=f"'{kernel_says}'")
        if (code := vm.wait_exit(30)) != 0:
            raise vm.fail(f"QEMU exited {code}")
        if "reboot(2) failed" in vm.console.text[start:]:
            raise vm.fail("reboot(2) failed")
        # Regression: the tmpfs on <rootfs>-lower/tmp kept the SquashFS
        # busy at every stop; it was only detached lazily.
        if "busy, detached lazily" in vm.console.text[start:]:
            raise vm.fail("a container mount was detached lazily at shutdown")


# The key the package-install scenario signs with (a test key: its seed is
# here for anyone to read).
TEST_KEY_SEED = bytes(range(1, 33))


@scenario(
    "package-install",
    "containerd installs a signed .aember package at its start (the old "
    "version kept for a rollback) and refuses an unsigned one",
)
def package_install(system: System) -> None:
    containers = system.containers()
    if not containers:
        raise AssertionError("containers.json lists no container")
    name = containers[0]["name"]
    work = system.log_dir / "package-install-work"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    installed = f"/{INSTALL_DIR}/{name}"
    image = system.image_copy_out(
        f"{installed}/image.squashfs", work / "image.squashfs"
    )
    config = system.container_config(name)
    lxc = system.image_file(f"{installed}/lxc.container.conf") or ""

    signed = work / f"{name}.aember"
    footer = aember_package.write_package(signed, config, lxc, image, TEST_KEY_SEED)
    rogue_config = dict(config, name="rogue")
    rogue = work / "rogue.aember"
    aember_package.write_package(rogue, rogue_config, lxc, image)  # unsigned

    board = dict(system.config("containers.json"), allow_unsigned=False)
    public = aember_package.public_key_text(ed25519.public_key(TEST_KEY_SEED))
    disk = system.image_with_files(
        {
            f"/{PACKAGES_DIR}/{signed.name}": signed.read_bytes(),
            f"/{PACKAGES_DIR}/{rogue.name}": rogue.read_bytes(),
            "/etc/aember/keys/systemtest.pub": public,
            f"/{CONTAINERS_JSON}": json.dumps(board, indent=2) + "\n",
        },
        "package-install",
    )
    with system.boot(rootfs=disk) as vm:
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        wait_all_running(system, vm)
        now = json.loads(vm.sh(f"cat {installed}/package.json"))
        if now.get("signed_by") != "systemtest":
            raise vm.fail(f"{name} wasn't installed from the signed package: {now}")
        if now.get("digest") != footer.digest.hex():
            raise vm.fail(f"{name}: installed digest {now.get('digest')}")
        prev = json.loads(vm.sh(f"cat {installed}.prev/package.json"))
        if prev.get("signed_by") is not None:
            raise vm.fail(f"{name}.prev isn't the version from the image: {prev}")
        listing = vm.sh(f"ls /{PACKAGES_DIR}").split()
        if listing != ["rogue.aember.rejected"]:
            raise vm.fail(f"/{PACKAGES_DIR} holds {listing}")
        code, _ = vm.run(f"test -e /{INSTALL_DIR}/rogue")
        if code == 0:
            raise vm.fail("the unsigned package was installed")


# ---------------------------------------------------------------------------
# A/B system updates (doc/system-updates.md)
# ---------------------------------------------------------------------------

UPDATES_DIR = "/var/lib/aember-updates"


def _system_image(system: System) -> Path:
    images = sorted(system.package_dir.glob(f"*{system_image.EXTENSION}"))
    if not is_ab_disk(system.rootfs) or not images:
        raise AssertionError(
            "not an A/B image: the board needs etc/aember/update.json "
            "(doc/system-updates.md)"
        )
    return images[0]


def derived_system_image(
    system: System,
    label: str,
    version: str,
    remove: Sequence[str] = (),
    source_disk: Path | None = None,
) -> Path:
    """A system image (.aember-os) for an update test: the packed one, or
    slot a of @p source_disk (an A/B disk a test set up, e.g. with more
    configs), with another version in /etc/aember/release.json and
    @p remove'd files (to break it); signed with the test key
    (TEST_KEY_SEED; boards with allow_unsigned take it anyway)."""
    work = system.log_dir / f"{label}-work"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    rootfs = work / "rootfs.img"
    manifest = system_image.read_manifest(_system_image(system))
    if source_disk is None:
        system_image.extract_rootfs(_system_image(system), rootfs)
    else:
        run_guestfish(
            [f"add-ro {source_disk}", "run", f"download {SYSTEM_PARTITION} {rootfs}"],
            what=str(rootfs),
            read_only=True,
        )
    release = work / "release.json"
    release.write_text(json.dumps({"version": version, "arch": manifest["arch"]}))
    script = [
        f"add {rootfs}",
        "run",
        "mount /dev/sda /",
        f"upload {release} /etc/aember/release.json",
    ]
    script += [f"rm {path}" for path in remove]
    script += ["umount /", "exit"]
    run_guestfish(script, what=str(rootfs))
    out = work / system_image.file_name(manifest["arch"], version)
    system_image.write(out, version, manifest["arch"], rootfs, TEST_KEY_SEED)
    rootfs.unlink()
    return out


def _disk_with_update(system: System, label: str, update: Path) -> Path:
    public = aember_package.public_key_text(ed25519.public_key(TEST_KEY_SEED))
    return system.image_with_files(
        {
            f"{UPDATES_DIR}/{update.name}": update.read_bytes(),
            "/etc/aember/keys/systemtest.pub": public,
        },
        label,
    )


def _install_and_reboot(system: System, vm: Vm, update: Path, version: str) -> None:
    vm.wait_ready(UP_TIMEOUT)
    vm.open_shell()
    wait_all_running(system, vm)
    vm.sh(f"aember-updated install {UPDATES_DIR}/{update.name}", timeout=300)
    status = json.loads(vm.sh("aember-updated status"))
    trial = status.get("trial") or {}
    if trial.get("slot") != "b" or status["slots"]["b"]["version"] != version:
        raise vm.fail(f"no trial of {version} in slot b: {status}")
    start = vm.console.mark()
    vm.send("(sleep 1; aember-updated reboot) & exit\n")
    vm.wait_for(r"reboot: Restarting system", 90, start, what="the reboot")
    vm.wait_exit(30)


@scenario(
    "ab-update",
    "aember-updated writes a signed system image to slot b; the next boot "
    "tries it and, once healthy, commits it",
)
def ab_update(system: System) -> None:
    version = "9.9.9-update"
    update = derived_system_image(system, "ab-update", version)
    disk = _disk_with_update(system, "ab-update", update)
    with system.boot(rootfs=disk, snapshot=False) as vm:
        _install_and_reboot(system, vm, update, version)
    with system.boot(rootfs=disk, snapshot=False) as vm:
        vm.wait_for(
            r"A/B: booting slot b \(9\.9\.9-update\), trial",
            60,
            what="the trial boot of slot b",
        )
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        wait_all_running(system, vm)
        release = json.loads(vm.sh("cat /etc/aember/release.json"))
        if release.get("version") != version:
            raise vm.fail(f"running {release}, not {version}")

        def committed() -> dict | None:
            s = json.loads(vm.sh("aember-updated status"))
            return s if s.get("primary") == "b" and not s.get("trial") else None

        status = vm.wait_until(committed, 120, "the commit of slot b")
        if status["slots"]["b"]["state"] != "good":
            raise vm.fail(f"slot b isn't good after the commit: {status}")
        # The data partition stayed: the containers run as before.
        if vm.run("ls /var/lib/aember/packages")[0] != 0:
            raise vm.fail("the data partition isn't /var/lib")


@scenario(
    "ab-rollback",
    "A system image whose PID 1 can't start: each trial boot fails and "
    "reboots; when the tries are used up the old system boots again",
)
def ab_rollback(system: System) -> None:
    version = "9.9.9-broken"
    update = derived_system_image(
        system, "ab-rollback", version, remove=["/usr/bin/aember"]
    )
    disk = _disk_with_update(system, "ab-rollback", update)
    with system.boot(rootfs=disk, snapshot=False) as vm:
        _install_and_reboot(system, vm, update, version)
    tries = json.loads(system.image_file("/etc/aember/update.json", disk) or "{}").get(
        "max_tries", 3
    )
    for attempt in range(tries):
        with system.boot(rootfs=disk, snapshot=False) as vm:
            vm.wait_for(
                r"A/B: booting slot b \(9\.9\.9-broken\), trial",
                60,
                what=f"trial boot {attempt + 1} of slot b",
            )
            vm.wait_for(
                r"The trial system failed to start; rebooting",
                60,
                what="the failed trial's reboot",
            )
            vm.wait_exit(60)
    with system.boot(rootfs=disk, snapshot=False) as vm:
        vm.wait_for(r"A/B: booting slot a", 60, what="the boot of slot a")
        vm.wait_ready(UP_TIMEOUT)
        vm.open_shell()
        wait_all_running(system, vm)
        status = json.loads(vm.sh("aember-updated status"))
        if (
            status.get("primary") != "a"
            or status.get("trial")
            or status["slots"]["b"]["state"] != "bad"
            or status.get("last_event") != f"rolled back {version}"
        ):
            raise vm.fail(f"no rollback in the state: {status}")
