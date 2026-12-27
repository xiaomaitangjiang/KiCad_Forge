"""Windows NSIS installer command-line and native uninstall regressions."""

import ctypes
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
import uuid

from scripts import build_installer as installer
from scripts.prepare_packaging import write_manifest
from scripts.stage_distribution import REQUIRED_LICENSES

PROJECT = Path(__file__).resolve().parents[2]
NSIS = PROJECT / "build/packaging-deps/mingw/x86_64/nsis/makensis.exe"


class InstallerBuildTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="KiForge installer ")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.source = self.root / "完成的 Windows bundle"
        for name in ("KiCad_Forge.exe", "kiforge-cli.exe", "runtime.dll", "webui/index.html",
                     "config/component_types.json",
                     "config/component_type_matching.json", "config/footprint_matching.json",
                     "plugins/git_version/manifest.json",
                     "plugins/git_version/plugin.py", "plugins/lcsc_import/manifest.json",
                     "plugins/lcsc_import/plugin.py", *(f"licenses/{name}" for name in REQUIRED_LICENSES)):
            path = self.source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"build asset")
        for name in ("runtime/python/python.exe", "runtime/python/Lib/site-packages/certifi/cacert.pem"):
            path = self.source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"private runtime")
        write_manifest(self.source / "runtime/python", "x86_64", platform="mingw")
        (self.source / "kforge-distribution.json").write_text('{"platform":"mingw"}')
        self.compiler = self.root / "NSIS tools/makensis.exe"
        self.compiler.parent.mkdir()
        self.compiler.write_bytes(b"compiler")
        self.output = self.root / "installer output"

    def args(self, *extra):
        return installer.parser().parse_args([
            "--source", str(self.source), "--nsis", str(self.compiler),
            "--output", str(self.output), "--version", "0.2.0", *extra])

    def test_argument_list_preserves_spaces_unicode_and_version(self):
        plan = installer.make_plan(self.args("--name", "KiForge review"))
        self.assertEqual(plan.command[0], str(self.compiler.resolve()))
        self.assertIn("/DKFORGE_SOURCE=" + str(self.source.resolve()), plan.command)
        self.assertIn("/DKFORGE_VERSION=0.2.0", plan.command)
        self.assertIn("/DKFORGE_OUTPUT=" + str(self.output / "KiForge review.exe"), plan.command)
        self.assertFalse(self.output.exists())

    def test_missing_build_assets_fail_before_compiler_runs(self):
        for name in ("KiCad_Forge.exe", "kiforge-cli.exe", "runtime.dll", "webui/index.html",
                     "config/component_type_matching.json", "plugins/lcsc_import/plugin.py",
                     "licenses/pcre2-LICENCE.md", "runtime/python/python.exe", "kforge-distribution.json"):
            path = self.source / name
            original = path.read_bytes()
            path.unlink()
            try:
                with self.subTest(name=name), self.assertRaises((OSError, ValueError)):
                    installer.make_plan(self.args())
            finally:
                path.write_bytes(original)
        self.assertFalse(self.output.exists())

    def test_names_cannot_inject_nsis_or_escape_output(self):
        for name in ("", ".", "..", "../escape", "a/b", "a\\b", "CON", "aux.txt",
                     "trailing.", "trailing ", "bad\nname", "bad?name", "setup.exe", "$TEMP"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                installer.make_plan(self.args("--name", name))

    def test_bad_version_and_overlapping_output_are_rejected(self):
        with self.assertRaises(ValueError):
            installer.make_plan(self.args("--version", "1.2.3\nExec bad"))
        with self.assertRaises(ValueError):
            installer.make_plan(self.args("--output", str(self.source / "installers")))

    def test_no_artifact_is_reported_for_compiler_failure_or_missing_output(self):
        plan = installer.make_plan(self.args())
        with mock.patch.object(installer.subprocess, "run", side_effect=subprocess.CalledProcessError(2, "makensis")):
            with self.assertRaises(subprocess.CalledProcessError):
                installer.compile_installer(plan)
        with mock.patch.object(installer.subprocess, "run"):
            with self.assertRaises(RuntimeError):
                installer.compile_installer(plan)

    def test_compiler_uses_no_shell_and_requires_the_expected_artifact(self):
        plan = installer.make_plan(self.args())
        def compile_fake(*args, **kwargs):
            self.assertEqual(args[0], plan.command)
            self.assertTrue(kwargs["check"])
            self.assertFalse(kwargs.get("shell", False))
            plan.artifact.parent.mkdir(parents=True, exist_ok=True)
            plan.artifact.write_bytes(b"installer")
        with mock.patch.object(installer.subprocess, "run", side_effect=compile_fake):
            self.assertEqual(installer.compile_installer(plan), plan.artifact)

    def test_uninstall_preserves_user_data_and_excludes_downloads(self):
        script = (PROJECT / "packaging/windows/kiforge.nsi").read_text(encoding="utf-8")
        uninstall = script.split('Section "Uninstall"', 1)[1]
        self.assertNotIn("$APPDATA", uninstall)
        self.assertNotIn('RMDir /r "$INSTDIR"', uninstall)
        self.assertNotIn('RMDir /r "$INSTDIR\\data"', uninstall)
        for name in ("fetched", "staging", "__pycache__", "node_modules"):
            self.assertIn("/x " + name, script)


@unittest.skipUnless(sys.platform == "win32" and NSIS.is_file(), "Prepared native NSIS compiler required")
class NativeUninstallTests(unittest.TestCase):
    def setUp(self):
        import winreg
        self.winreg = winreg
        self.temporary = tempfile.TemporaryDirectory(prefix="KiForge native uninstall ")
        self.root = Path(self.temporary.name).resolve()
        self.identity = "KiCad_Forge_Test_" + uuid.uuid4().hex
        self.settings = "Software\\" + self.identity
        self.registration = "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" + self.identity
        self.install = self.root / "installed app with spaces"
        self.addCleanup(self.cleanup)
        source = self.root / "payload"
        for name in ("KiCad_Forge.exe", "kiforge-cli.exe", "runtime.dll", "kforge-distribution.json",
                     "runtime/python/python.exe", "webui/index.html",
                     "config/component_types.json", "config/component_type_matching.json",
                     "config/footprint_matching.json",
                     "plugins/test/plugin.py", "licenses/test.txt"):
            file = source / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_bytes(b"disposable installer fixture")
        script = (PROJECT / "packaging/windows/kiforge.nsi").read_text(encoding="utf-8")
        script = script.replace('Software\\KiCad_Forge"', self.settings + '"')
        script = script.replace('Uninstall\\KiCad_Forge"', 'Uninstall\\' + self.identity + '"')
        script = script.replace("KiCad Forge", self.identity)
        script = script.replace('InstallDir "$LOCALAPPDATA\\Programs\\KiCad_Forge"',
                                'InstallDir "' + str(self.install) + '"')
        script = script.replace('Section "Start Menu Shortcuts"\n', '')
        self.assertNotIn('$LOCALAPPDATA\\Programs\\KiCad_Forge', script)
        self.assertNotIn('Software\\KiCad_Forge"', script)
        self.assertNotIn('Uninstall\\KiCad_Forge"', script)
        nsi = self.root / "test.nsi"
        nsi.write_text(script, encoding="utf-8")
        setup = self.root / "setup.exe"
        subprocess.run([str(NSIS), "/V2", "/DKFORGE_SOURCE=" + str(source),
                        "/DKFORGE_OUTPUT=" + str(setup), "/DKFORGE_VERSION=0.0.0",
                        "/DKFORGE_LICENSE=" + str(PROJECT / "LICENSE"),
                        "/DKFORGE_ICON=" + str(PROJECT / "resources/icons/app.ico"), str(nsi)],
                       check=True, capture_output=True, timeout=60)
        subprocess.run([str(setup), "/S"], cwd=self.root,
                       check=True, capture_output=True, timeout=30)
        self.assertTrue((self.install / "Uninstall.exe").is_file())
        self.assertTrue((self.install / "kiforge-cli.exe").is_file())
        self.assertTrue(self.registered())

    def cleanup(self):
        reg = self.winreg
        for view in (reg.KEY_WOW64_32KEY, reg.KEY_WOW64_64KEY):
            for key in (self.registration, self.settings):
                try:
                    reg.DeleteKeyEx(reg.HKEY_CURRENT_USER, key, view)
                except FileNotFoundError:
                    pass
        for directory in (Path.home() / "Desktop",
                          Path.home() / "AppData/Roaming/Microsoft/Windows/Start Menu/Programs" / self.identity):
            for name in (self.identity + ".lnk", "Uninstall.lnk"):
                (directory / name).unlink(missing_ok=True)
            if directory.name == self.identity and directory.exists():
                directory.rmdir()
        self.temporary.cleanup()

    def registered(self):
        reg = self.winreg
        for view in (reg.KEY_WOW64_32KEY, reg.KEY_WOW64_64KEY):
            try:
                with reg.OpenKey(reg.HKEY_CURRENT_USER, self.registration, 0, reg.KEY_READ | view):
                    return True
            except FileNotFoundError:
                pass
        return False

    def assert_settings_removed(self):
        reg = self.winreg
        for view in (reg.KEY_WOW64_32KEY, reg.KEY_WOW64_64KEY):
            with self.assertRaises(FileNotFoundError):
                reg.OpenKey(reg.HKEY_CURRENT_USER, self.settings, 0, reg.KEY_READ | view)

    def uninstall(self):
        runner = self.root / "uninstall-runner.exe"
        shutil.copy2(self.install / "Uninstall.exe", runner)
        command = subprocess.list2cmdline([str(runner), "/S"]) + " _?=" + str(self.install)
        return subprocess.run(command, cwd=self.install, capture_output=True, timeout=30)

    def test_uninstall_removes_empty_installation_and_registration(self):
        result = self.uninstall()
        self.assertEqual(result.returncode, 0)
        self.assertFalse(self.install.exists())
        self.assertFalse(self.registered())
        self.assert_settings_removed()

    def test_locked_file_reports_failure_and_keeps_uninstaller_for_retry(self):
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32,
                                      ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
        kernel.CreateFileW.restype = ctypes.c_void_p
        kernel.CloseHandle.argtypes = [ctypes.c_void_p]
        handle = kernel.CreateFileW(str(self.install / "KiCad_Forge.exe"), 0x80000000, 3, None, 3, 0, None)
        self.assertNotEqual(handle, ctypes.c_void_p(-1).value)
        try:
            result = self.uninstall()
            self.assertNotEqual(result.returncode, 0)
            self.assertTrue(self.registered())
            self.assertTrue((self.install / "Uninstall.exe").is_file())
        finally:
            kernel.CloseHandle(handle)
        self.assertEqual(self.uninstall().returncode, 0)
        self.assertFalse(self.install.exists())
        self.assertFalse(self.registered())
        self.assert_settings_removed()

    def test_default_uninstall_preserves_portable_data_and_unrelated_files(self):
        data = self.install / "data/meta.db"
        data.parent.mkdir()
        data.write_bytes(b"user database")
        unrelated = self.install / "personal.txt"
        unrelated.write_bytes(b"user file")
        self.assertEqual(self.uninstall().returncode, 0)
        self.assertEqual(data.read_bytes(), b"user database")
        self.assertEqual(unrelated.read_bytes(), b"user file")
        self.assertFalse((self.install / "KiCad_Forge.exe").exists())
        self.assertFalse(self.registered())
        self.assert_settings_removed()


if __name__ == "__main__":
    unittest.main()
