"""
`aember rpi flash --device /dev/sdX`: write the SD image to a card.

On native Linux a card reader is a disk as soon as it's plugged in. On WSL
it is only visible after `usbipd attach --wsl` (from Windows, usbipd-win).
Without --device the command lists the disks it could write to, and on WSL
how to attach the reader if there are none. The dev container is
privileged and sees the host's block devices, including WSL's own virtual
disks: every write is checked first and refused unless the device is
removable, not a virtual disk, not larger than an SD card, big enough for
the image and not mounted. The user
confirms the exact device before anything is written.
"""

import logging
import os
import re
import subprocess
from dataclasses import dataclass
from pathlib import Path

from aember.config import rpi

log = logging.getLogger("aember.rpi.flash")

_DEVICE = re.compile(r"^/dev/(sd[a-z]+|mmcblk[0-9]+)$")


@dataclass
class BlockDevice:
    path: str
    name: str
    size: int
    removable: bool
    model: str
    usb: bool = False


def describe(device: str, sys_block: Path = Path("/sys/block")) -> BlockDevice:
    m = _DEVICE.match(device)
    if not m:
        raise ValueError(f"{device}: give a whole disk like /dev/sdX or /dev/mmcblkN")
    name = m.group(1)
    base = sys_block / name
    if not base.exists():
        raise FileNotFoundError(f"{device}: no such disk (on WSL: usbipd attach?)")

    def read(rel: str) -> str:
        p = base / rel
        return p.read_text().strip() if p.exists() else ""

    return BlockDevice(
        path=device,
        name=name,
        size=int(read("size") or 0) * 512,
        removable=read("removable") == "1",
        model=read("device/model") or read("device/name"),
        # /sys/block/sdX links into the USB device tree for USB readers
        usb="/usb" in base.resolve().as_posix(),
    )


def candidates(sys_block: Path = Path("/sys/block")) -> list[BlockDevice]:
    """Disks that look like a card or stick: removable or on USB, not a
    virtual disk, with a medium in (size > 0)."""
    out = []
    for base in sorted(sys_block.iterdir()) if sys_block.is_dir() else []:
        device = f"/dev/{base.name}"
        if not _DEVICE.match(device):
            continue
        dev = describe(device, sys_block)
        if dev.size == 0 or "virtual disk" in dev.model.lower():
            continue
        if dev.removable or dev.usb:
            out.append(dev)
    return out


def on_wsl(osrelease: Path = Path("/proc/sys/kernel/osrelease")) -> bool:
    """WSL's kernel (also seen from a container on it) says "microsoft"."""
    try:
        return "microsoft" in osrelease.read_text().lower()
    except OSError:
        return False


WSL_ATTACH = (
    "On WSL, Windows keeps USB devices until usbipd-win hands one over:\n"
    "  1. once: winget install --exact dorssel.usbipd-win\n"
    "  2. once per reader, admin PowerShell: usbipd list, then\n"
    "     usbipd bind --busid <BUSID>\n"
    "  3. after every plug-in, PowerShell: usbipd attach --wsl --busid <BUSID>"
)


def no_device_message(
    found: list[BlockDevice], command: str, kind: str, wsl: bool
) -> str:
    """What `<command>` without --device prints: the disks to choose from,
    or how to make the reader appear."""
    if found:
        example = f"{command} -d {found[0].path}"
        lines = [f"Give the disk to write with --device, e.g. {example}:"]
        for d in found:
            how = "removable" if d.removable else "USB, not removable: --force"
            lines.append(
                f"  {d.path}  {d.size / 1024**3:6.1f} GiB  "
                f"{d.model or 'unknown model'}  ({how})"
            )
        return "\n".join(lines)
    text = f"No disk found that looks like {kind}: plug in the card reader or stick."
    return f"{text}\n{WSL_ATTACH}" if wsl else text


def problems(
    dev: BlockDevice,
    image_size: int,
    mounts: str,
    force: bool,
    max_bytes: int = rpi.MAX_CARD_BYTES,
    kind: str = "an SD card",
) -> list[str]:
    """Why writing to @p dev is refused (empty: OK)."""
    out = []
    if "virtual disk" in dev.model.lower():
        out.append(f"{dev.path} is a virtual disk ({dev.model}), not {kind}")
    if not dev.removable and not force:
        out.append(f"{dev.path} is not removable (some USB readers aren't: --force)")
    if dev.size > max_bytes and not force:
        out.append(f"{dev.path} is {dev.size / 1024**3:.0f} GiB: too big for {kind}")
    if dev.size < image_size:
        out.append(
            f"{dev.path} ({dev.size} B) is smaller than the image ({image_size} B)"
        )
    mounted = [
        line.split()[0]
        for line in mounts.splitlines()
        if line.split() and re.match(rf"^/dev/{dev.name}(p?[0-9]+)?$", line.split()[0])
    ]
    if mounted:
        out.append(f"{dev.path} is mounted ({', '.join(mounted)}): unmount it first")
    return out


RPI_DONE = (
    "Done: put the card into the Raspberry Pi 4. The console is on HDMI "
    "(USB keyboard: `d` opens the debug shell); kernel messages also on "
    "GPIO 14/15, 115200 8N1."
)


def flash(
    image: Path,
    device: str,
    yes: bool,
    force: bool,
    confirm,
    max_bytes: int = rpi.MAX_CARD_BYTES,
    kind: str = "an SD card",
    build_hint: str = "aember rpi image",
    done: str = RPI_DONE,
) -> None:
    if not image.exists():
        raise FileNotFoundError(f"{image} not found: run `{build_hint}` first")
    dev = describe(device)
    errors = problems(
        dev,
        image.stat().st_size,
        Path("/proc/mounts").read_text(),
        force,
        max_bytes=max_bytes,
        kind=kind,
    )
    if errors:
        raise RuntimeError("Refusing to write: " + "; ".join(errors))

    summary = (
        f"Write {image.name} ({image.stat().st_size / 1024**2:.0f} MiB) to "
        f"{dev.path} ({dev.model or 'unknown model'}, {dev.size / 1024**3:.1f} GiB)?"
        f" EVERYTHING on {dev.path} is lost."
    )
    if not yes and not confirm(summary):
        log.info("Not written.")
        return

    log.info("Writing %s to %s", image, dev.path)
    # dd as root (the device is root's); conv=fsync: on the card when done.
    cmd = [
        "dd",
        f"if={image}",
        f"of={dev.path}",
        "bs=4M",
        "conv=fsync",
        "status=progress",
    ]
    if os.geteuid() != 0:
        cmd = ["sudo", *cmd]
    subprocess.run(cmd, check=True)
    subprocess.run(["sync"], check=False)
    log.info(done)
