"""Distribution contents and macOS installation behavior, without native SDKs."""

import json
import hashlib
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from scripts.stage_distribution import REQUIRED_LICENSES
from unittest import mock

from scripts import smoke_macos
from scripts import stage_distribution as distribution
from scripts.prepare_packaging import write_manifest
from scripts.package import stage_bundle
from scripts.prepare_dependencies import verify
from scripts.verify_distributions import verify_distributions
from scripts.app_version import read_version


class DistributionTests(unittest.TestCase):
    def setUp(self):
        signer = mock.patch.object(distribution, "seal_bundle")
        self.mac_signer = signer.start()
        self.addCleanup(signer.stop)
        self.temp = tempfile.TemporaryDirectory(prefix="KiForge distribution ")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.source = self.root / "编译结果"
        self.output = self.root / "payload"
        for name in ("KiCad_Forge", "KiCad_Forge.exe", "kiforge-cli", "kiforge-cli.exe", "runtime.dll",
                     "webui/dist/index.html", "config/component_types.json",
                     "config/component_type_matching.json",
                     "plugins/git_version/manifest.json", "plugins/git_version/plugin.py",
                     "plugins/lcsc_import/manifest.json", "plugins/lcsc_import/plugin.py",
                     "config/footprint_matching.json",
                     *(f"licenses/{name}" for name in REQUIRED_LICENSES)):
            path = self.source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("build asset", encoding="utf-8")
        self.runtime = self.root / "runtime"
        for name in ("bin/python3", "lib/python3.12/site-packages/certifi/cacert.pem",
                     "licenses/LICENSE.cpython.txt"):
            path = self.runtime / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("runtime asset", encoding="utf-8")
        macho = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x100000C, 0, 2, 1, 24, 0, 0)
        macho += struct.pack("<IIIIII", 0x32, 24, 1, 0x000B0000, 0x000F0000, 0)
        (self.source / "KiCad_Forge").write_bytes(macho)
        (self.source / "kiforge-cli").write_bytes(macho)
        (self.runtime / "bin/python3").write_bytes(macho)
        write_manifest(self.runtime, "arm64", platform="macosx")
        self.version_patch = mock.patch.object(distribution, "read_version", return_value="0.2.0")
        self.version_patch.start()
        self.addCleanup(self.version_patch.stop)

    def write_build_meta(self, platform):
        suffix = ".exe" if platform == "mingw" else ""
        meta = dict(schema_version=1, plat=platform, arch="arm64" if platform == "macosx" else "x86_64",
                    mode="release", version="0.2.0")
        for name, key in (("KiCad_Forge", "binary_sha256"), ("kiforge-cli", "cli_sha256")):
            path = self.source / (name + suffix)
            if path.exists():
                meta[key] = hashlib.sha256(path.read_bytes()).hexdigest()
        (self.source / "kforge-build-meta.json").write_text(json.dumps(meta))

    def runtime_for(self, platform):
        self.write_build_meta(platform)
        if platform == "macosx":
            return self.runtime
        runtime = self.root / ("runtime-" + platform)
        for name in (("python.exe", "Lib/site-packages/certifi/cacert.pem") if platform == "mingw"
                     else ("bin/python3", "lib/python3.12/site-packages/certifi/cacert.pem")):
            path = runtime / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"private runtime")
        write_manifest(runtime, "x86_64", platform=platform)
        return runtime

    def test_stale_or_debug_binaries_are_rejected(self):
        runtime = self.runtime_for("mingw")
        metadata = self.source / "kforge-build-meta.json"
        original = json.loads(metadata.read_text())
        for field, value in (("mode", "debug"), ("cli_sha256", "0"*64), ("version", "0.1.0")):
            metadata.write_text(json.dumps({**original, field: value}))
            with self.subTest(field=field), self.assertRaises(ValueError):
                distribution.stage_distribution(self.source, self.output, "mingw", "x86_64",
                                                "0.2.0", runtime=runtime)

    def stage(self, platform="macosx", **kwargs):
        return distribution.stage_distribution(self.source, self.output, platform,
                                               "arm64" if platform == "macosx" else "x86_64",
                                               "0.2.0", runtime=self.runtime_for(platform),
                                               **kwargs)

    def test_windows_and_linux_ship_private_python_and_distribution_marker(self):
        for platform, executable in (("mingw", "python.exe"), ("linux", "bin/python3")):
            output = self.root / ("payload-" + platform)
            distribution.stage_distribution(self.source, output, platform, "x86_64", "0.2.0",
                                            runtime=self.runtime_for(platform))
            self.assertTrue((output / "runtime/python" / executable).is_file())
            metadata = json.loads((output / "kforge-distribution.json").read_text())
            self.assertEqual(metadata["platform"], platform)
            self.assertEqual(metadata["arch"], "x86_64")
            self.assertFalse((output / "data").exists())

    def test_all_platforms_reject_a_missing_private_runtime(self):
        for platform in ("mingw", "linux", "macosx"):
            with self.subTest(platform=platform), self.assertRaisesRegex((ValueError, OSError), "Python|runtime"):
                distribution.stage_distribution(self.source, self.output, platform, "x86_64", "0.2.0")
        self.assertFalse(self.output.exists())

    def test_runtime_for_another_os_or_modified_files_is_rejected(self):
        runtime = self.runtime_for("mingw")
        write_manifest(runtime, "x86_64", platform="linux")
        with self.assertRaisesRegex(ValueError, "platform"):
            distribution.stage_distribution(self.source, self.output, "mingw", "x86_64", "0.2.0", runtime=runtime)
        write_manifest(runtime, "x86_64", platform="mingw")
        (runtime / "python.exe").write_bytes(b"modified")
        with self.assertRaisesRegex(ValueError, "SHA256"):
            distribution.stage_distribution(self.source, self.output, "mingw", "x86_64", "0.2.0", runtime=runtime)
        self.assertFalse(self.output.exists())

    def test_mac_is_a_launchable_bundle_with_separate_resources_and_runtime(self):
        self.stage()
        contents = self.output / "KiCad Forge.app/Contents"
        with (contents / "Info.plist").open("rb") as stream:
            info = plistlib.load(stream)
        self.assertEqual(info["CFBundleExecutable"], "KiCad_Forge")
        self.assertEqual(info["CFBundlePackageType"], "APPL")
        self.assertEqual(info["CFBundleShortVersionString"], "0.2.0")
        self.assertEqual(info["LSMinimumSystemVersion"], "11.0.0")
        self.assertTrue((contents / "MacOS/KiCad_Forge").is_file())
        self.assertTrue((contents / "MacOS/kiforge-cli").is_file())
        self.assertTrue((contents / "Resources/webui/dist/index.html").is_file())
        self.assertTrue((contents / "Resources/python/bin/python3").is_file())
        self.assertTrue((contents / "Resources/python/lib/python3.12/site-packages/certifi/cacert.pem").is_file())
        self.mac_signer.assert_called_once()
        self.assertEqual(self.mac_signer.call_args.args[0].name, "KiCad Forge.app")
        self.assertEqual(self.mac_signer.call_args.args[1], "arm64")
        self.assertFalse((contents / "MacOS/data").exists())
        self.assertFalse((contents / "Resources/data").exists())

    def test_platform_packages_do_not_ship_user_data_or_plugin_downloads(self):
        for name in ("data/meta.db", "plugins/lcsc_import/fetched/private.json",
                     "plugins/lcsc_import/__pycache__/plugin.pyc"):
            path = self.source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("private")
        self.stage("mingw")
        self.assertTrue((self.output / "KiCad_Forge.exe").is_file())
        self.assertTrue((self.output / "kiforge-cli.exe").is_file())
        self.assertFalse((self.output / "data").exists())
        self.assertFalse((self.output / "plugins/lcsc_import/fetched").exists())
        self.assertFalse((self.output / "plugins/lcsc_import/__pycache__").exists())
        self.assertTrue((self.source / "data/meta.db").is_file())

    def test_missing_footprint_rules_rejects_distribution(self):
        (self.source / "config/footprint_matching.json").unlink()
        with self.assertRaisesRegex(FileNotFoundError, "footprint_matching[.]json"):
            self.stage()
        self.assertFalse(self.output.exists())

    def test_missing_asset_preserves_existing_output(self):
        self.output.mkdir()
        (self.output / "previous").write_text("keep")
        (self.source / "webui/dist/index.html").unlink()
        with self.assertRaises(FileNotFoundError):
            self.stage()
        self.assertEqual((self.output / "previous").read_text(), "keep")

    def test_mac_requires_matching_prepared_python(self):
        (self.runtime / "kforge-runtime.json").write_text(json.dumps({"arch": "x86_64"}))
        with self.assertRaisesRegex(ValueError, "architecture"):
            self.stage()
        self.assertFalse(self.output.exists())
        with self.assertRaisesRegex((ValueError, FileNotFoundError), "Python"):
            distribution.stage_distribution(self.source, self.output, "macosx", "arm64", "0.2.0")

    def test_bad_versions_and_overlapping_paths_are_rejected(self):
        for version in ("v1.2.3", "1.2", "1.2.3;command", "1\n2.3.4"):
            with self.subTest(version=version), self.assertRaises(ValueError):
                distribution.stage_distribution(self.source, self.output, "mingw", "x86_64", version)
        for output in (self.source, self.source / "nested", self.source.parent):
            with self.subTest(output=output), self.assertRaises(ValueError):
                distribution.stage_distribution(self.source, output, "mingw", "x86_64", "0.2.0",
                                                runtime=self.runtime_for("mingw"))

    def test_copy_failure_preserves_previous_output(self):
        self.output.mkdir()
        (self.output / "previous").write_text("keep")
        with mock.patch.object(distribution.shutil, "copytree", side_effect=OSError("copy failed")):
            with self.assertRaises(OSError):
                self.stage()
        self.assertEqual((self.output / "previous").read_text(), "keep")

    def test_mac_signing_failure_preserves_previous_output(self):
        self.output.mkdir()
        (self.output / "previous").write_text("keep")
        self.mac_signer.side_effect = RuntimeError("signature verification failed")
        with self.assertRaisesRegex(RuntimeError, "signature verification failed"):
            self.stage()
        self.assertEqual((self.output / "previous").read_text(), "keep")

    def test_mac_rejects_a_windows_or_wrong_architecture_binary(self):
        for binary in (b"MZ" + bytes(64), struct.pack("<II", 0xFEEDFACF, 0x1000007) +
                       (self.source / "KiCad_Forge").read_bytes()[8:]):
            (self.source / "KiCad_Forge").write_bytes(binary)
            with self.assertRaises(ValueError):
                self.stage()
        self.assertFalse(self.output.exists())

    def test_redirected_input_is_rejected(self):
        path = self.source / "plugins/lcsc_import/outside"
        try:
            path.symlink_to(self.runtime, target_is_directory=True)
        except OSError as error:
            self.skipTest("Symlinks unavailable: " + str(error))
        with self.assertRaises(ValueError):
            self.stage("linux")
        self.assertFalse(self.output.exists())

    def test_footprint_matching_seed_is_valid_and_referenced_in_packaging(self):
        repo_root = Path(__file__).resolve().parents[2]
        seed = json.loads((repo_root / "config/footprint_matching.json").read_text(encoding="utf-8"))
        self.assertEqual(seed["schema_version"], 1)
        self.assertEqual(seed["revision"], 0)
        self.assertGreaterEqual(len(seed["rules"]), 5)
        self.assertGreaterEqual(len(seed["package_aliases"]), 10)
        self.assertIsInstance(seed["settings"]["min_score"], (int, float))
        self.assertIsInstance(seed["settings"]["top_k_per_symbol"], (int, float))
        for key in ("ki_fp_filter", "rule_match", "package_token", "pin_count_exact",
                    "name_similarity", "same_component_library"):
            self.assertIsInstance(seed["settings"]["weights"][key], (int, float))
        stage_py = (repo_root / "scripts/stage_distribution.py").read_text(encoding="utf-8")
        self.assertIn("footprint_matching.json", stage_py)
        nsi = (repo_root / "packaging/windows/kiforge.nsi").read_text(encoding="utf-8")
        self.assertIn("footprint_matching.json", nsi)

    def test_installed_app_smoke_decodes_utf8_plugin_info_under_cp1252_locale(self):
        repo_root = Path(__file__).resolve().parents[2]
        app = self.root / "installed-mingw"
        home = self.root / "isolated-home"
        log_dir = self.root / "smoke-logs"
        app.mkdir()
        home.mkdir()
        for plugin_name in ("git_version", "lcsc_import"):
            shutil.copytree(repo_root / "plugins" / plugin_name, app / "plugins" / plugin_name)

        cli_bin = app / "kiforge-cli.exe"
        py_bin = app / "runtime/python/python.exe"
        host_bin = app / "KiCad_Forge.exe"
        real_popen = subprocess.Popen

        class _ReachedHostLaunch(Exception):
            pass

        def fake_popen(args, *pos, **kwargs):
            cmd = list(args)
            if kwargs.get("text") and not kwargs.get("encoding"):
                kwargs["encoding"] = "cp1252"
            if cmd[0] == str(cli_bin) and cmd[1:] == ["--version"]:
                return real_popen(
                    [sys.executable, "-E", "-c", f"print('kiforge-cli {read_version()}')"],
                    *pos,
                    **kwargs,
                )
            if cmd[0] == str(py_bin) and "-c" in cmd:
                return real_popen(
                    [sys.executable, "-E", "-B", "-X", "utf8", "-c", f"print({str(py_bin)!r})"],
                    *pos,
                    **kwargs,
                )
            if cmd[0] == str(py_bin):
                return real_popen([sys.executable, *cmd[1:]], *pos, **kwargs)
            if cmd[0] == str(host_bin):
                raise _ReachedHostLaunch()
            raise AssertionError(f"Unexpected subprocess command: {cmd}")

        with mock.patch.object(smoke_macos.subprocess, "Popen", side_effect=fake_popen):
            with self.assertRaises(_ReachedHostLaunch):
                smoke_macos.check_app(app, home, log_dir, platform="mingw")


class BundleAndReleaseOutputTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="KiCad Forge package ")
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name).resolve()
        self.build = self.directory / "build"
        self.build.mkdir()
        self.binary = self.build / "KiCad_Forge"
        self.binary.write_bytes(b"test application")
        (self.build / "kiforge-cli").write_bytes(b"test CLI")
        for name in ("webui", "plugins", "config", "licenses", "data"):
            (self.build / name).mkdir()
        for name in REQUIRED_LICENSES:
            (self.build / "licenses" / name).write_text(name, encoding="utf-8")
        (self.build / "webui/index.html").write_text("built frontend", encoding="utf-8")
        (self.build / "config/component_types.json").write_text("{}", encoding="utf-8")
        (self.build / "config/component_type_matching.json").write_text("{}", encoding="utf-8")
        (self.build / "config/footprint_matching.json").write_text("{}", encoding="utf-8")
        (self.build / "config/package_types.json").write_text("{}", encoding="utf-8")
        (self.build / "data/private.db").write_bytes(b"user data")
        cache = self.build / "plugins/example/__pycache__"
        cache.mkdir(parents=True)
        (cache / "module.pyc").write_bytes(b"cache")
        fetched = self.build / "plugins/example/fetched"
        fetched.mkdir()
        (fetched / "private.kicad_sym").write_bytes(b"runtime cache")
        self.output = self.directory / "dist"

    def test_bundle_contains_licenses_assets_and_empty_data_directory(self):
        archive = stage_bundle(self.binary, "portable", self.output)
        with zipfile.ZipFile(archive) as bundle:
            names = set(bundle.namelist())
        self.assertIn("portable/KiCad_Forge", names)
        self.assertIn("portable/kiforge-cli", names)
        self.assertIn("portable/licenses/pcre2-LICENCE.md", names)
        self.assertIn("portable/licenses/sljit-LICENSE.txt", names)
        self.assertIn("portable/webui/index.html", names)
        self.assertIn("portable/config/component_types.json", names)
        self.assertIn("portable/config/component_type_matching.json", names)
        self.assertNotIn("portable/config/package_types.json", names)
        self.assertIn("portable/data/", names)
        self.assertFalse(any("private" in name or "__pycache__" in name for name in names))

    def test_missing_license_fails_before_existing_bundle_is_modified(self):
        previous = self.output / "portable"
        previous.mkdir(parents=True)
        marker = previous / "keep.txt"
        marker.write_text("previous bundle", encoding="utf-8")
        (self.build / "licenses/sljit-LICENSE.txt").unlink()
        with self.assertRaises(FileNotFoundError):
            stage_bundle(self.binary, "portable", self.output)
        self.assertEqual(marker.read_text(encoding="utf-8"), "previous bundle")

    def test_bundle_name_cannot_escape_output_or_contain_the_input(self):
        for name in ("", ".", "..", "../outside", "a/b", "a\\b", "C:outside"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                stage_bundle(self.binary, name, self.output)
        with self.assertRaises(ValueError):
            stage_bundle(self.binary, self.build.name, self.build.parent)
        self.assertTrue(self.binary.is_file())

    def test_dependency_hash_mismatch_and_missing_file_are_rejected(self):
        with self.assertRaises(RuntimeError):
            verify(self.binary, "0" * 64)
        with self.assertRaises(RuntimeError):
            verify(self.directory / "missing.archive", "0" * 64)

    def write_dist_artifact(self, platform, arch, extension, content=b"package"):
        artifact = self.output / f"KiCad_Forge-{platform}-{arch}-0.2.0.{extension}"
        artifact.parent.mkdir(parents=True, exist_ok=True)
        artifact.write_bytes(content)
        return artifact

    def test_all_four_native_platforms_require_their_installers_and_archives(self):
        for platform, arch, extensions in (("linux", "x86_64", ("deb", "tar.gz", "zip")),
                                            ("mingw", "x86_64", ("exe", "zip")),
                                            ("macosx", "arm64", ("dmg", "zip")),
                                            ("macosx", "x86_64", ("dmg", "zip"))):
            expected = [self.write_dist_artifact(platform, arch, extension) for extension in extensions]
            self.assertEqual(verify_distributions(self.output, platform, arch, "0.2.0"), expected)

    def test_linux_archives_and_version_boundaries(self):
        self.write_dist_artifact("linux", "x86_64", "tar.gz")
        zip_path = self.write_dist_artifact("linux", "x86_64", "zip")
        with self.assertRaisesRegex(FileNotFoundError, "deb"):
            verify_distributions(self.output, "linux", "x86_64", "0.2.0")
        self.assertEqual(verify_distributions(self.output, "linux", "x86_64", "0.2.0", ["zip"]), [zip_path])
        with self.assertRaises(ValueError):
            verify_distributions(self.output, "linux", "x86_64", "0.2.0", ["nsis"])
        ver_file = self.output / "VERSION"
        for data in (b"0.0.0\n", b"65535.65535.65535\r\n", b"1.2.0"):
            ver_file.write_bytes(data)
            self.assertEqual(read_version(ver_file), data.decode().strip())
        for data in (b"01.0.0", b"65536.1.0", b"1.2.0\n\n", b"1.2.0 "):
            ver_file.write_bytes(data)
            with self.assertRaises(ValueError):
                read_version(ver_file)

    def test_empty_installer_mismatched_version_or_bad_platform_rejected(self):
        self.write_dist_artifact("macosx", "arm64", "zip")
        self.write_dist_artifact("macosx", "arm64", "dmg", b"")
        self.write_dist_artifact("macosx", "x86_64", "dmg")
        with self.assertRaisesRegex(ValueError, "empty"):
            verify_distributions(self.output, "macosx", "arm64", "0.2.0")
        with self.assertRaises(FileNotFoundError):
            verify_distributions(self.output, "macosx", "arm64", "0.3.0")
        for platform, version in (("unknown", "0.2.0"), ("linux", "../0.2.0")):
            with self.assertRaises(ValueError):
                verify_distributions(self.output, platform, "x86_64", version)


if __name__ == "__main__":
    unittest.main()
