import logging
from aember.config.build import build_jobs
from aember.core.context import Context
from aember.core.step import Step
from aember.utils.runner import CommandRunner

from .sdk_build import build_dir, install_dir, sdk_shell

log = logging.getLogger("aember.build")


class BuildStep(Step):
    def cmake_command(self, ctx: Context) -> list[str]:
        return [
            "cmake",
            "--build",
            str(build_dir(ctx)),
            "--parallel",
            str(build_jobs()),
        ]

    def run(self, ctx: Context) -> None:
        log.info("Building project (%s / %s)", ctx.architecture, ctx.variant)
        build_dir(ctx).mkdir(parents=True, exist_ok=True)
        ctx.data["build_dir"] = build_dir(ctx)
        ctx.data["install_dir"] = install_dir(ctx)
        CommandRunner.run(sdk_shell(ctx, self.cmake_command(ctx)), shell=True)
        # One CMake project: install the tree (bin/, services/, tests) the
        # pack and test steps read.
        CommandRunner.run(
            sdk_shell(ctx, ["cmake", "--install", str(build_dir(ctx))]), shell=True
        )
        log.info("Build step completed successfully")
