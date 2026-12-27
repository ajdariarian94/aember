"""The AppImage builder's pure parts and its two scripts."""

import io
import struct
import subprocess
import tarfile
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest import mock

from aember.config import appimage as cfg
from aember.steps.appimage import build

FILES = Path(build.__file__).parent / "files"


class PinnedTest(unittest.TestCase):
    def test_downloads_are_pinned(self):
        for url, digest in (
            (cfg.RUNTIME_URL, cfg.RUNTIME_SHA256),
            (cfg.SLIRP4NETNS_URL, cfg.SLIRP4NETNS_SHA256),
        ):
            self.assertTrue(url.startswith("https://github.com/"), url)
            self.assertRegex(url, r"/download/v\d+\.\d+\.\d+/")  # a release
            self.assertRegex(digest, r"^[0-9a-f]{64}$")


class PayloadTest(unittest.TestCase):
    def test_icon_is_a_valid_png(self):
        png = build.icon_png(32)
        self.assertTrue(png.startswith(b"\x89PNG\r\n\x1a\n"))
        width, height = struct.unpack(">II", png[16:24])
        self.assertEqual((width, height), (32, 32))
        idat = png.index(b"IDAT")
        length = struct.unpack(">I", png[idat - 4 : idat])[0]
        raw = zlib.decompress(png[idat + 4 : idat + 4 + length])
        self.assertEqual(len(raw), 32 * (1 + 32 * 4))

    def test_desktop_entry(self):
        self.assertIn("Exec=AppRun", build.DESKTOP)
        self.assertIn("Icon=aember", build.DESKTOP)
        self.assertIn("Terminal=false", build.DESKTOP)  # we open our own window

    def test_terminal_script_bundles_xterm_libs_but_never_glibc(self):
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "xterm").write_bytes(b"xterm")
            ldd = ""
            for name in ("libXaw.so.7", "libc.so.6", "libm.so.6", "libfontconfig.so.1"):
                (t / name).write_bytes(name.encode())
                ldd += f"\t{name} => {t / name} (0x1)\n"
            ldd += "\t/lib64/ld-linux-x86-64.so.2 (0x4)\n"
            (t / "ldd.txt").write_text(ldd)
            bin_dir = t / "bin"
            bin_dir.mkdir()
            for cmd, body in (
                ("apt-get", ":"),
                ("dpkg-query", "echo xterm 372-1"),
                ("ldd", f"cat {t}/ldd.txt"),
                ("tar", ":"),
            ):
                (bin_dir / cmd).write_text(f"#!/bin/sh\n{body}\n")
                (bin_dir / cmd).chmod(0o755)
            script = build.terminal_script().replace("/usr/bin/xterm", str(t / "xterm"))
            script = script.replace("/out", str(t / "out"))
            env = {"PATH": f"{bin_dir}:/usr/bin:/bin"}
            subprocess.run(["sh", "-c", script], check=True, env=env)
            self.assertEqual(
                sorted(p.name for p in (t / "out" / "lib").iterdir()),
                ["libXaw.so.7", "libfontconfig.so.1"],
            )
            self.assertTrue((t / "out" / "xterm").exists())

    def test_terminal_is_fetched_once_and_cached(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            (src / "lib").mkdir(parents=True)
            (src / "xterm").write_bytes(b"x")
            (src / "lib" / "libXaw.so.7").write_bytes(b"l")
            buf = io.BytesIO()
            with tarfile.open(fileobj=buf, mode="w") as tar:
                tar.add(src, arcname=".")
            done = subprocess.CompletedProcess([], 0, stdout=buf.getvalue())
            downloads = Path(tmp) / "downloads"
            with mock.patch.object(build.subprocess, "run", return_value=done) as run:
                xterm, libs = build.terminal(downloads)
                build.terminal(downloads)
            self.assertEqual(run.call_count, 1)
            self.assertIn(cfg.TERMINAL_IMAGE, run.call_args.args[0])
            self.assertEqual(xterm.read_bytes(), b"x")
            self.assertEqual([p.name for p in libs], ["libXaw.so.7"])


class ScriptsTest(unittest.TestCase):
    def test_shell_syntax(self):
        for name in ("AppRun", "aember-sandbox"):
            with self.subTest(name=name):
                r = subprocess.run(["sh", "-n", str(FILES / name)], capture_output=True)
                self.assertEqual(r.returncode, 0, r.stderr.decode())

    def test_apprun_help(self):
        r = subprocess.run(
            ["sh", str(FILES / "AppRun"), "--help"], capture_output=True, text=True
        )
        self.assertEqual(r.returncode, 0)
        self.assertIn("pkexec", r.stdout)
        self.assertIn("kill -USR2 1", r.stdout)

    def test_sandbox_isolation(self):
        text = (FILES / "aember-sandbox").read_text()
        start = text.index("unshare --mount")
        unshare = text[start : text.index("&\n", start)]
        for ns in ("--mount", "--pid", "--net", "--cgroup", "--uts", "--ipc"):
            self.assertIn(ns, unshare)
        self.assertIn("--propagation private", unshare)  # mounts never leak
        self.assertIn("--kill-child", unshare)  # helper gone: aember gone
        self.assertIn("--disable-host-loopback", text)  # no way to host's lo
        self.assertIn("exec chroot $R /usr/bin/aember --root --chroot", text)
        self.assertNotIn("--rbind /dev", text)  # own /dev, not the host's
        self.assertIn('mount --bind "$CONSOLE" $R/dev/console', text)
        # The console comes from stage 1: a background job's stdin would be
        # /dev/null (no debug shell, found in the no-FUSE test).
        self.assertIn("CONSOLE=$(tty", text)
        self.assertIn('"$CONSOLE" <&0 &', text)

    def test_apprun_keeps_helper_outside_fuse(self):
        text = (FILES / "AppRun").read_text()
        self.assertIn("--appimage-offset", text)
        self.assertIn('rm -rf "$W"', text)

    def test_containers_get_no_x11_display(self):
        # The X11 passthrough was for the old Qt monitor container; the
        # aember-monitor container draws on /dev/fb0 or offscreen.
        for name in ("AppRun", "aember-sandbox"):
            text = (FILES / name).read_text()
            for gone in ("xhost", "lxc-extra.conf", "X11-unix", "xcb"):
                self.assertNotIn(gone, text, f"{gone} in {name}")


if __name__ == "__main__":
    unittest.main()
