"""
What `aember app pack --services` and `--no-containers` change: the lists of
a staged overlay (never resources/ itself), before anything is packed.

    --services a,b     services.json starts exactly these, in this order
    --no-containers    containers.json lists none (its bridges stay)

Whatever the lists don't name isn't packed, so rewriting them is enough.
"""

import json
import logging
from pathlib import Path

from aember.utils.containers import CONTAINERS_JSON, read_containers_json
from aember.utils.services import (
    SERVICES_DIR,
    SERVICES_JSON,
    builtin_configs,
    service_names,
)

from .system import UPDATE_JSON, UPDATED_SERVICE

log = logging.getLogger("aember.pack.selection")

CONTAINERD_SERVICE = "aember-containerd"


def parse_services(value: str | None) -> list[str] | None:
    """--services' value as names; None when the option isn't given."""
    if value is None:
        return None
    names = [n.strip() for n in value.split(",")]
    if not all(names):
        raise ValueError(f"--services {value!r}: an empty service name")
    twice = sorted({n for n in names if names.count(n) > 1})
    if twice:
        raise ValueError(f"--services names {', '.join(twice)} twice")
    return names


def _known_services(overlay: Path, root: Path) -> set[str]:
    own = {p.parent.name for p in (overlay / SERVICES_DIR).glob("*/config.json")}
    return own | set(builtin_configs(root))


def _write(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2) + "\n")


def apply_selection(
    overlay: Path, root: Path, services: list[str] | None, containers: bool
) -> None:
    """Rewrite the lists in @p overlay (a staged copy). Raises ValueError for
    a selection that couldn't work on the device."""
    if not containers:
        config = read_containers_json(overlay)
        config["containers"] = []
        _write(overlay / CONTAINERS_JSON, config)
        log.info("No containers (--no-containers)")
    if services is None:
        return

    known = _known_services(overlay, root)
    unknown = [n for n in services if n not in known]
    if unknown:
        raise ValueError(
            f"--services: unknown {', '.join(unknown)} "
            f"(known: {', '.join(sorted(known)) or 'none'})"
        )
    listed = {e["name"]: e for e in service_names(overlay)}
    # A service the board lists keeps its entry (its dependencies).
    entries = [listed.get(n, {"name": n}) for n in services]
    for entry in entries:
        needs = [d for d in entry.get("dependencies", []) if d not in services]
        if needs:
            raise ValueError(
                f"--services: {entry['name']} needs {', '.join(needs)}, "
                "which isn't selected"
            )
    names = [e["name"] for e in read_containers_json(overlay).get("containers", [])]
    if names and CONTAINERD_SERVICE not in services:
        raise ValueError(
            f"--services leaves out {CONTAINERD_SERVICE}, but the image has "
            f"containers ({', '.join(names)}): select it or add --no-containers"
        )
    _write(overlay / SERVICES_JSON, {"services": entries})
    log.info("Services selected: %s", ", ".join(services))

    if UPDATED_SERVICE not in services and (overlay / UPDATE_JSON).exists():
        # A/B slots without aember-updated: nothing would commit an update.
        (overlay / UPDATE_JSON).unlink()
        log.warning(
            "Without %s: one root partition instead of A/B slots, this image "
            "can't install system updates",
            UPDATED_SERVICE,
        )
