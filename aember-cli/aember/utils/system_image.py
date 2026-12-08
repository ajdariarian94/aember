"""
System images (`.aember-os`, doc/system-updates.md): one A/B slot's root
file system in one compressed, signed file, for `aember-updated` on the
device. Same footer as an `.aember` package (utils/aember_package.py), a
different signature context, so a signed container package never passes as
a system image or the other way round.

    <payload: one xz stream of a ustar tar of
        manifest.json   {"format": 1, "version": ..., "arch": ...}
        rootfs.img      the ext4 file system, written to the slot as is>
    <footer: 160 bytes>
"""

from __future__ import annotations

import io
import json
import lzma
import os
import tarfile
from pathlib import Path

from . import aember_package as ap
from . import ed25519

SIGNATURE_CONTEXT = b"aember-os-v1\0"
EXTENSION = ".aember-os"
MEMBERS = ("manifest.json", "rootfs.img")
FORMAT = 1


def file_name(arch: str, version: str) -> str:
    return f"aember-os-{arch}-v{version}{EXTENSION}"


def write(
    out: Path, version: str, arch: str, rootfs: Path, seed: bytes | None = None
) -> ap.Footer:
    """Write @p out from the ext4 image @p rootfs, signed with @p seed (a
    private key) unless None. Reproducible for the same inputs."""
    manifest = {"format": FORMAT, "version": version, "arch": arch}
    manifest_bytes = (json.dumps(manifest, indent=2) + "\n").encode()
    tmp = out.with_name(out.name + ".tmp")
    with open(tmp, "wb") as f:
        writer = ap._CompressingWriter(f)
        with tarfile.open(
            fileobj=writer, mode="w|", format=tarfile.USTAR_FORMAT
        ) as tar:
            tar.addfile(
                ap._member(MEMBERS[0], len(manifest_bytes)),
                io.BytesIO(manifest_bytes),
            )
            with open(rootfs, "rb") as img:
                tar.addfile(ap._member(MEMBERS[1], os.fstat(img.fileno()).st_size), img)
        writer.finish()
        footer = ap.Footer(writer.size, writer.sha.digest())
        if seed is not None:
            footer.key_id = ap.key_id(ed25519.public_key(seed))
            footer.signature = ed25519.sign(
                seed, footer.signed_message(SIGNATURE_CONTEXT)
            )
        f.write(footer.to_bytes())
    tmp.replace(out)
    return footer


def verify(
    path: Path, keys: dict[str, bytes], allow_unsigned: bool = False
) -> str | None:
    """The key that signed @p path (None: unsigned and allowed); raises
    aember_package.PackageError like the device would refuse it."""
    return ap.verify(path, keys, allow_unsigned, context=SIGNATURE_CONTEXT)


def _members(path: Path):
    """(name, file object) of each member, streamed."""
    footer = ap.read_footer(path)

    class Payload(io.RawIOBase):
        def __init__(self) -> None:
            self.f = open(path, "rb")
            self.left = footer.payload_size
            self.xz = lzma.LZMADecompressor(format=lzma.FORMAT_XZ)
            self.buf = b""

        def readable(self) -> bool:
            return True

        def readinto(self, b) -> int:
            while not self.buf:
                if self.xz.eof:
                    return 0
                chunk = self.f.read(min(self.left, 1 << 20)) if self.left else b""
                self.left -= len(chunk)
                if not chunk and self.xz.needs_input:
                    raise ap.PackageError(f"{path}: the payload ends early")
                self.buf = self.xz.decompress(chunk, 1 << 20)
            n = min(len(b), len(self.buf))
            b[:n] = self.buf[:n]
            self.buf = self.buf[n:]
            return n

        def close(self) -> None:
            self.f.close()
            super().close()

    stream = Payload()
    try:
        with tarfile.open(
            fileobj=stream, mode="r|", format=tarfile.USTAR_FORMAT
        ) as tar:
            for i, m in enumerate(tar):
                if i >= len(MEMBERS) or m.name != MEMBERS[i] or not m.isreg():
                    raise ap.PackageError(
                        f"{path}: unexpected member {m.name!r} (want {list(MEMBERS)})"
                    )
                yield m.name, tar.extractfile(m)
    except lzma.LZMAError as e:
        raise ap.PackageError(f"{path}: the payload is not xz ({e})") from e
    finally:
        stream.close()


def read_manifest(path: Path) -> dict:
    for name, f in _members(path):
        if name == MEMBERS[0]:
            return json.loads(f.read())
    raise ap.PackageError(f"{path}: no manifest")


def extract_rootfs(path: Path, out: Path) -> dict:
    """Write the root file system to @p out; returns the manifest."""
    manifest: dict | None = None
    for name, f in _members(path):
        if name == MEMBERS[0]:
            manifest = json.loads(f.read())
        else:
            with open(out, "wb") as o:
                while chunk := f.read(1 << 20):
                    o.write(chunk)
    if manifest is None:
        raise ap.PackageError(f"{path}: no manifest")
    return manifest
