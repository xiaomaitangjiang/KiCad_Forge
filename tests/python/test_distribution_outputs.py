"""CI must publish every expected native installer, not only an archive."""

from pathlib import Path
import json
import subprocess
import sys
from unittest import mock
import tempfile
import unittest

from scripts.verify_distributions import verify_distributions
from scripts.app_version import read_version


class DistributionOutputTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name).resolve()

    def test_release_driver_checks_windows_binaries_before_packaging(self):
        with mock.patch.object(sys, "path", [str(Path(__file__).resolve().parents[2] / "scripts"), *sys.path]):
            import release
        for platform, host, skip in (("win32", "mingw", False), ("win32", "mingw", True), ("linux", "linux", False)):
            with self.subTest(platform=platform, skip=skip):
                commands = []
                def run(command, **kwargs):
                    commands.append(command)
                    if command[:2] == ["xmake", "f"]:
                        build = Path(command[command.index("-o") + 1])
                        target = build / host / "x86_64/release"
                        target.mkdir(parents=True)
                        (target / "kforge-build-meta.json").write_text(json.dumps(dict(
                            plat=host, arch="x86_64", mode="release", version=read_version())))
                    if any(Path(arg).name == "check_mingw_imports.py" for arg in command):
                        raise subprocess.CalledProcessError(1, command)
                argv = ["release.py", "--arch", "x86_64", "--output", str(self.root / "out")]
                if skip:
                    argv.append("--skip-tests")
                # The simulated win32 host must not depend on the real Windows-only shutil.which path.
                with mock.patch.object(release.platform, "machine", return_value="amd64"), mock.patch.object(release, "ROOT", self.root), mock.patch.object(sys, "argv", argv), \
                        mock.patch.object(sys, "platform", platform), mock.patch.object(subprocess, "run", run), \
                        mock.patch.object(release.shutil, "which", return_value="npm"), \
                        mock.patch.object(release, "verify_distributions", return_value=[]):
                    if host == "mingw" and not skip:
                        with self.assertRaises(subprocess.CalledProcessError):
                            release.main()
                        config = next(cmd for cmd in commands if cmd[:2] == ["xmake", "f"])
                        expected = Path(config[config.index("-o") + 1]) / "mingw/x86_64/release"
                        self.assertEqual(commands[-1][-1], str(expected))
                        self.assertFalse(any(cmd[:2] == ["xmake", "pack"] for cmd in commands))
                    else:
                        release.main()
                        self.assertTrue(any(cmd[:2] == ["xmake", "pack"] for cmd in commands))

    def write(self, platform, arch, extension, content=b"package"):
        path = self.root / f"KiCad_Forge-{platform}-{arch}-0.2.0.{extension}"
        path.write_bytes(content)
        return path

    def test_all_four_native_platforms_require_their_installers_and_archives(self):
        for platform, arch, extensions in (("linux", "x86_64", ("deb", "tar.gz", "zip")),
                                            ("mingw", "x86_64", ("exe", "zip")),
                                            ("macosx", "arm64", ("dmg", "zip")),
                                            ("macosx", "x86_64", ("dmg", "zip"))):
            expected = [self.write(platform, arch, extension) for extension in extensions]
            self.assertEqual(verify_distributions(self.root, platform, arch, "0.2.0"), expected)

    def test_linux_archives_without_a_deb_do_not_pass(self):
        self.write("linux", "x86_64", "tar.gz")
        self.write("linux", "x86_64", "zip")
        with self.assertRaisesRegex(FileNotFoundError, "deb"):
            verify_distributions(self.root, "linux", "x86_64", "0.2.0")

    def test_selected_formats_and_version_boundaries(self):
        archive = self.write("linux", "x86_64", "zip")
        self.assertEqual(verify_distributions(self.root, "linux", "x86_64", "0.2.0", ["zip"]), [archive])
        with self.assertRaises(ValueError):
            verify_distributions(self.root, "linux", "x86_64", "0.2.0", ["nsis"])
        path = self.root / "VERSION"
        for data in (b"0.0.0\n", b"65535.65535.65535\r\n", b"1.2.0"):
            path.write_bytes(data)
            self.assertEqual(read_version(path), data.decode().strip())
        for data in (b"01.0.0", b"65536.1.0", b"1.2.0\n\n", b"1.2.0 "):
            path.write_bytes(data)
            with self.assertRaises(ValueError):
                read_version(path)

    def test_empty_installer_wrong_architecture_or_version_do_not_pass(self):
        self.write("macosx", "arm64", "zip")
        self.write("macosx", "arm64", "dmg", b"")
        self.write("macosx", "x86_64", "dmg")
        with self.assertRaisesRegex(ValueError, "empty"):
            verify_distributions(self.root, "macosx", "arm64", "0.2.0")
        with self.assertRaises(FileNotFoundError):
            verify_distributions(self.root, "macosx", "arm64", "0.3.0")

    def test_unknown_platform_or_injected_version_is_rejected(self):
        for platform, version in (("unknown", "0.2.0"), ("linux", "../0.2.0")):
            with self.assertRaises(ValueError):
                verify_distributions(self.root, platform, "x86_64", version)


if __name__ == "__main__":
    unittest.main()
