"""
A/B system images (doc/system-updates.md). A board opts in with
`etc/aember/update.json` in its overlay; `aember app pack` then writes,
instead of the one-partition rootfs image:

- `aember-rootfs.img`: a GPT disk with three partitions, found on the device
  by name: `aember-a` (the system, slot a), `aember-b` (empty until the
  first update), `aember-data` (/var/lib: containers, keys, the A/B state);
- `aember-os-<arch>-v<V>.aember-os`: slot a's file system as a system image
  for updates, signed with $AEMBER_PACKAGE_KEY when set;
- `ab.json`: the board's update.json, so tools know the layout.

Everything under the trees' var/lib goes to the data partition, so an update
of the system never touches what the device keeps.
"""

from __future__ import annotations

import json
import logging
import math
import os
import shutil
import subprocess
from pathlib import Path

from aember.core.context import Context
from aember.utils import aember_package, system_image

from .rootfs import (
    SIZE_EXTRA_MB,
    SIZE_MARGIN,
    _tree_size,
    run_guestfish,
    tar_in_commands,
)

log = logging.getLogger("aember.pack")

UPDATE_JSON = Path("etc/aember/update.json")
RELEASE_JSON = Path("etc/aember/release.json")
SLOTS_STATE = Path("aember-slots/slots.json")
UPDATED_SERVICE = "aember-updated"
DEFAULT_SLOT_MB = 256
DEFAULT_DATA_MB = 512
MARKER = "ab.json"
# var/lib as a tree again (hard links), for the images that keep one root
# partition (USB, Pi, AppImage): without the A/B state.
VAR_LIB_TREE = "var_lib_root"


def var_lib_tree(package_dir: Path) -> Path:
    """The packed var/lib for images without A/B slots (exists only after
    an A/B pack; add it to their trees)."""
    return package_dir / VAR_LIB_TREE


GPT_ALIGN_MB = 1  # first partition at 1 MiB; the backup GPT in the last MiB
SECTORS_PER_MB = 2048


def update_config(overlay_root: Path) -> dict | None:
    """The board's update.json, or None (no A/B slots)."""
    path = overlay_root / UPDATE_JSON
    if not path.exists():
        return None
    config = json.loads(path.read_text())
    if not isinstance(config, dict):
        raise RuntimeError(f"{path}: not a JSON object")
    for key in ("slot_size_mb", "data_size_mb"):
        if key in config and (not isinstance(config[key], int) or config[key] < 16):
            raise RuntimeError(f"{path}: {key} must be an integer >= 16")
    return config


def write_release(tree: Path, version: str, arch: str) -> None:
    """/etc/aember/release.json: what this system is (aember-updated reports
    it and checks images against its arch)."""
    path = tree / RELEASE_JSON
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"version": version, "arch": arch}, indent=2) + "\n")


def check_updated_listed(overlay_root: Path) -> None:
    services = json.loads((overlay_root / "etc/aember/services.json").read_text())
    names = [s.get("name") for s in services.get("services", [])]
    if UPDATED_SERVICE not in names:
        raise RuntimeError(
            f"{overlay_root / UPDATE_JSON} turns on A/B slots, but services.json "
            f"doesn't start {UPDATED_SERVICE}: nothing would ever commit an "
            "update (each would roll back)"
        )


def split_var_lib(trees: list[Path], data_root: Path) -> None:
    """Move every tree's var/lib into @p data_root (later trees win), leaving
    an empty var/lib as the mount point."""
    if data_root.exists():
        shutil.rmtree(data_root)
    data_root.mkdir(parents=True)
    for tree in trees:
        var_lib = tree / "var" / "lib"
        if not var_lib.is_dir():
            continue
        shutil.copytree(var_lib, data_root, dirs_exist_ok=True, symlinks=True)
        shutil.rmtree(var_lib)
        var_lib.mkdir()


def fs_size_mb(*trees: Path) -> int:
    needed = sum(_tree_size(t) for t in trees if t.exists()) / (1024 * 1024)
    return math.ceil(needed * SIZE_MARGIN) + SIZE_EXTRA_MB


def initial_state(version: str) -> dict:
    """slots.json as the device starts: a holds the system, b is empty."""
    return {
        "primary": "a",
        "trial": None,
        "booted": "",
        "slots": {
            "a": {"state": "good", "version": version},
            "b": {"state": "empty", "version": ""},
        },
        "last_event": "",
    }


def new_ext4(path: Path, size_mb: int, label: str) -> None:
    """An empty ext4 file system in the (sparse) file @p path. Inode tables
    and journal are written now, like rootfs.mkfs_ext4: no ext4lazyinit
    writes on the device's first boot."""
    with path.open("wb") as f:
        f.truncate(size_mb * 1024 * 1024)
    subprocess.run(
        ["mke2fs", "-F", "-q", "-t", "ext4", "-E",
         "lazy_itable_init=0,lazy_journal_init=0", "-L", label, str(path)],
        check=True,
    )  # fmt: skip


def signing_seed() -> bytes | None:
    key = os.environ.get("AEMBER_PACKAGE_KEY")
    if not key:
        return None
    return aember_package.read_private_key(Path(key))


def create_ab_images(
    ctx: Context,
    trees: list[Path],
    package_dir: Path,
    config: dict,
    version: str,
) -> tuple[Path, Path]:
    """The A/B disk and the system image from @p trees (initramfs tree,
    services, packages, overlay, ...: the same trees as the one-partition
    image, in the same order). Returns (disk, system image)."""
    trees = [t for t in trees if t.exists()]
    data_root = package_dir / "data_root"
    split_var_lib(trees, data_root)
    flat = var_lib_tree(package_dir)
    shutil.rmtree(flat, ignore_errors=True)
    shutil.copytree(
        data_root, flat / "var" / "lib", copy_function=os.link, symlinks=True
    )
    state = data_root / SLOTS_STATE
    state.parent.mkdir(parents=True, exist_ok=True)
    state.write_text(json.dumps(initial_state(version), indent=2) + "\n")

    slot_mb = int(config.get("slot_size_mb", DEFAULT_SLOT_MB))
    data_mb = int(config.get("data_size_mb", DEFAULT_DATA_MB))
    rootfs_mb = fs_size_mb(*trees)
    if rootfs_mb > slot_mb:
        raise RuntimeError(
            f"the system needs a {rootfs_mb} MB file system, the slots are "
            f"{slot_mb} MB (slot_size_mb in {UPDATE_JSON})"
        )
    if fs_size_mb(data_root) > data_mb:
        raise RuntimeError(
            f"var/lib needs {fs_size_mb(data_root)} MB, the data partition is "
            f"{data_mb} MB (data_size_mb in {UPDATE_JSON})"
        )

    # Slot a's and the data partition's file systems, each in a file of its
    # own (slot a's is also the system image). mke2fs runs here on the
    # files, not in the libguestfs appliance: there a whole disk's name
    # isn't guestfish's (it was /dev/sdb on CI). guestfish then fills them
    # (tar-in: files owned by root).
    slot_img = package_dir / "aember-slot.img"
    data_img = package_dir / "aember-data.img"
    fill = [
        (slot_img, rootfs_mb, "aember-root", trees),
        (data_img, data_mb, "aember-data", [data_root]),
    ]
    try:
        for image_file, mb, label, contents in fill:
            new_ext4(image_file, mb, label)
            tars = package_dir / f"{label}-tars"
            script = [f"add {image_file}", "run", "mount /dev/sda /"]
            script += tar_in_commands(contents, tars)
            script += ["umount /", "exit"]
            log.info("Building the %s file system (%d MB)", label, mb)
            try:
                run_guestfish(script, what=str(image_file))
            finally:
                shutil.rmtree(tars, ignore_errors=True)

        # The disk: GPT, a, b, data; the file systems copied in.
        disk = package_dir / "aember-rootfs.img"
        total_mb = 2 * GPT_ALIGN_MB + 2 * slot_mb + data_mb
        with disk.open("wb") as f:
            f.truncate(total_mb * 1024 * 1024)
        start = GPT_ALIGN_MB * SECTORS_PER_MB
        script = [
            f"add {disk}",
            f"add {slot_img} readonly:true",
            f"add {data_img} readonly:true",
            "run",
            "part-init /dev/sda gpt",
        ]
        for i, (name, mb) in enumerate(
            (("aember-a", slot_mb), ("aember-b", slot_mb), ("aember-data", data_mb)),
            start=1,
        ):
            end = start + mb * SECTORS_PER_MB - 1
            script += [
                f"part-add /dev/sda p {start} {end}",
                f"part-set-name /dev/sda {i} {name}",
            ]
            start = end + 1
        script += [
            "copy-device-to-device /dev/sdb /dev/sda1",
            "copy-device-to-device /dev/sdc /dev/sda3",
            "exit",
        ]
        log.info(
            "Building the A/B disk (%d MB: 2 x %d MB slots, %d MB data) at %s",
            total_mb,
            slot_mb,
            data_mb,
            disk,
        )
        run_guestfish(script, what=str(disk))
    finally:
        data_img.unlink(missing_ok=True)

    image = package_dir / system_image.file_name(ctx.architecture, version)
    seed = signing_seed()
    log.info(
        "Writing the system image %s (%s)", image.name, "signed" if seed else "unsigned"
    )
    system_image.write(image, version, ctx.architecture, slot_img, seed)
    slot_img.unlink()

    (package_dir / MARKER).write_text(json.dumps(config, indent=2) + "\n")
    return disk, image


def is_ab_disk(path: Path) -> bool:
    """Whether @p path is an A/B disk: GPT whose first partition is named
    aember-a (the kernel then needs `aember.ab`, not root=)."""
    try:
        with path.open("rb") as f:
            header = f.read(1024)
            if header[512:520] != b"EFI PART":
                return False
            f.seek(1024)  # LBA 2: the partition entries
            entry = f.read(128)
    except OSError:
        return False
    name = entry[56:128].decode("utf-16-le", errors="replace").split("\0")[0]
    return name == "aember-a"
