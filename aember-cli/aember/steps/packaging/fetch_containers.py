"""
Containers a board names by GitHub repository and version (containers.json):

    {"name": "aember-auth", "repo": "ajdariarian94/aember-auth",
     "version": "0.1.1"}

`aember app pack` takes <name>-<arch>.aember from that repository's release
v<version> into the staged overlay. The version is always an exact one, so
the same commit packs the same containers, and the package must be signed by
a key in the board's etc/aember/keys, even where allow_unsigned is on: it
comes from the network. Entries without "repo" are packed from the overlay's
own packages, as before.
"""

import logging
import re
import shutil
import urllib.error
import urllib.request
from pathlib import Path

from aember.utils import aember_package
from aember.utils.containers import KEYS_DIR, package_path, read_containers_json

log = logging.getLogger("aember.pack.fetch")

NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*")
REPO = re.compile(rf"{NAME.pattern}/{NAME.pattern}")
VERSION = re.compile(r"\d+\.\d+\.\d+(-[A-Za-z0-9.]+)?")
TIMEOUT_S = 60


def fetched_entries(overlay: Path) -> list[dict]:
    """containers.json's entries with a repo. Raises ValueError for one that
    isn't a repository with an exact version."""
    entries = []
    for entry in read_containers_json(overlay).get("containers", []):
        if "repo" not in entry and "version" not in entry:
            continue
        for key, pattern, example in (
            ("name", NAME, "aember-auth"),
            ("repo", REPO, "owner/repository"),
            ("version", VERSION, "0.1.1 (never 'latest')"),
        ):
            value = entry.get(key)
            if not isinstance(value, str) or not pattern.fullmatch(value):
                raise ValueError(
                    f"containers.json: {entry['name']}: {key} {value!r} is not "
                    f"like {example}"
                )
        entries.append(entry)
    return entries


def release_url(entry: dict, architecture: str) -> str:
    return (
        f"https://github.com/{entry['repo']}/releases/download/"
        f"v{entry['version']}/{entry['name']}-{architecture}.aember"
    )


def _download(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_name(dest.name + ".part")
    try:
        with urllib.request.urlopen(url, timeout=TIMEOUT_S) as r, tmp.open("wb") as f:
            shutil.copyfileobj(r, f, 1 << 20)
    except (OSError, urllib.error.URLError) as e:
        tmp.unlink(missing_ok=True)
        raise RuntimeError(f"cannot download {url}: {e}") from e
    tmp.replace(dest)


def fetch_containers(overlay: Path, architecture: str, cache: Path) -> list[str]:
    """Put the packages of fetched_entries() into @p overlay (a staged copy),
    keeping the downloads in @p cache. Returns their names. Raises
    aember_package.PackageError for one that isn't signed by the board's
    keys or is damaged; it isn't kept."""
    entries = fetched_entries(overlay)
    keys = aember_package.load_keys(overlay / KEYS_DIR)
    for entry in entries:
        name, version = entry["name"], entry["version"]
        url = release_url(entry, architecture)
        cached = cache / entry["repo"] / version / url.rsplit("/", 1)[1]
        if not cached.exists():
            log.info("Downloading %s", url)
            _download(url, cached)
        try:
            signed_by = aember_package.verify(cached, keys)
        except aember_package.PackageError:
            cached.unlink()
            raise
        dest = package_path(overlay, name)
        dest.parent.mkdir(parents=True, exist_ok=True)
        # The pinned version wins over a package installed locally.
        shutil.copyfile(cached, dest)
        log.info("Container %s %s, signed by %s", name, version, signed_by)
    return [e["name"] for e in entries]
