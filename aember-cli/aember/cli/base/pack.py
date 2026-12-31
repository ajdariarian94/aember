# aember/cli/base/pack.py

from pathlib import Path

import typer  # type: ignore
from aember.config.architecture import Architecture
from aember.config.build_type import BuildType
from aember.core.context import Context
from aember.core.pipeline import Pipeline
from aember.steps.packaging.pack import PackStep
from aember.steps.packaging.selection import parse_services


def pack(
    architecture: Architecture = typer.Option(
        Architecture.x64_linux,
        help="Target architecture",
        case_sensitive=False,
    ),
    build_type: BuildType = typer.Option(
        BuildType.release,
        help="Build type",
        case_sensitive=False,
    ),
    build_tests: bool = typer.Option(
        False,
        "--with-tests/--no-tests",
        help="Enable unit tests",
    ),
    board: str = typer.Option(
        None,
        "--board",
        help="Board profile: resources/boards/<board>/rootfs over the "
        "architecture's (e.g. its own modules.json)",
    ),
    overlays: list[Path] = typer.Option(
        [],
        "--overlay",
        help="A directory copied over the image's files, after the board's: "
        "what belongs to one installation and not in this repository, e.g. "
        "etc/aember/auth/auth.json (repeatable)",
    ),
    services: str = typer.Option(
        None,
        "--services",
        help="Only these services, comma-separated (e.g. "
        "aember-netd,aember-containerd), instead of services.json's list",
    ),
    containers: bool = typer.Option(
        True,
        "--containers/--no-containers",
        help="With the containers containers.json lists, or none (the OS alone)",
    ),
):
    ctx = Context(
        architecture=architecture.value,
        build_type=build_type.value,
        build_tests=build_tests,
    )
    ctx.data["board"] = board
    ctx.data["overlays"] = overlays
    try:
        ctx.data["services"] = parse_services(services)
    except ValueError as e:
        raise typer.BadParameter(str(e)) from e
    ctx.data["containers"] = containers

    Pipeline(
        [
            PackStep(),
        ]
    ).run(ctx)
