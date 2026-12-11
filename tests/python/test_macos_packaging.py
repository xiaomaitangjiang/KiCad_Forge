"""macOS signing and ZIP archive packaging regressions, without a Mac SDK."""

from pathlib import Path
import plistlib
import subprocess
import tempfile
import unittest
from unittest import mock

from scripts import build_macos_zip as archive
from scripts import sign_macos_bundle as signing


class MacSigningTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="KiForge signing ")
        self.addCleanup(self.temporary.cleanup)
        self.app = Path(self.temporary.name).resolve() / "KiCad Forge.app"
        contents = self.app / "Contents"
        (contents / "MacOS").mkdir(parents=True)
        (contents / "Frameworks").mkdir()
        self.main = contents / "MacOS/KiCad_Forge"
        self.main.write_bytes(b"\xcf\xfa\xed\xfe" + bytes(64))
        self.library = contents / "Frameworks/private.dylib"
        self.library.write_bytes(b"\xca\xfe\xba\xbe" + bytes(64))
        with (contents / "Info.plist").open("wb") as stream:
            plistlib.dump({"CFBundleIdentifier": "com.kicadforge.desktop",
                          "CFBundleExecutable": "KiCad_Forge"}, stream)

    def test_native_inventory_recognizes_thin_and_universal_code_but_not_scripts(self):
        (self.app / "Contents/MacOS/helper.py").write_text("print('a script')")
        self.assertEqual(set(signing.native_files(self.app)), {self.main, self.library})

    def test_native_temporary_directory_alias_can_be_used_to_verify_a_bundle(self):
        original_path = Path(self.temporary.name) / "KiCad Forge.app"
        self.assertEqual(signing.check_app(original_path), self.app)

    def test_nested_and_outer_signatures_are_checked_with_strict_validation(self):
        with mock.patch.object(signing, "run") as run:
            signing.verify_bundle(self.app)
        self.assertEqual(run.call_args_list, [
            mock.call(["/usr/bin/codesign", "--verify", "--strict", "--verbose=2", str(self.library)]),
            mock.call(["/usr/bin/codesign", "--verify", "--deep", "--strict", "--verbose=2", str(self.app)])])

    def test_a_bad_nested_signature_blocks_bundle_validation(self):
        with mock.patch.object(signing, "run", side_effect=subprocess.CalledProcessError(1, "codesign")) as run:
            with self.assertRaises(subprocess.CalledProcessError):
                signing.verify_bundle(self.app)
        self.assertEqual(run.call_count, 1)

    def test_gatekeeper_rejection_is_reported_and_never_labelled_as_trusted(self):
        rejected = subprocess.CompletedProcess([], 3, "", "rejected\nsource=no usable signature\n")
        with mock.patch.object(signing.subprocess, "run", return_value=rejected):
            result = signing.assessment(self.app)
        self.assertFalse(result["accepted"])
        self.assertIn("rejected", result["details"])

    def test_duplicate_runtime_names_fail_before_moving_any_native_file(self):
        runtime = self.app / "Contents/Resources/python"
        for name in ("bin/python3", "lib/first/duplicate.dylib", "lib/second/duplicate.dylib"):
            path = runtime / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b"\xcf\xfa\xed\xfe" + bytes(64))
        with mock.patch.object(signing, "run") as run:
            with self.assertRaisesRegex(ValueError, "collision"):
                signing.relocate_python(self.app)
            run.assert_not_called()
        for name in ("bin/python3", "lib/first/duplicate.dylib", "lib/second/duplicate.dylib"):
            self.assertTrue((runtime / name).is_file())
            self.assertFalse((runtime / name).is_symlink())

    def test_unrelated_bundles_are_rejected_before_signing(self):
        with (self.app / "Contents/Info.plist").open("wb") as stream:
            plistlib.dump({"CFBundleIdentifier": "another.app", "CFBundleExecutable": "Other"}, stream)
        with mock.patch.object(signing, "run") as run:
            with self.assertRaises(ValueError):
                signing.verify_bundle(self.app)
            run.assert_not_called()


class MacZipTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="KiForge mac zip ")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name).resolve()
        self.source = self.root / "payload"
        self.source.mkdir()
        self.output = self.root / "artifacts"

    def fake_ditto(self, command, **kwargs):
        self.assertFalse(kwargs.get("shell", False))
        if "-c" in command:
            self.assertIn("--keepParent", command)
            self.assertIn("--sequesterRsrc", command)
            Path(command[-1]).write_bytes(b"native ZIP")
        return subprocess.CompletedProcess(command, 0, "", "")

    def test_generated_archive_is_checked_after_extraction_before_publication(self):
        with mock.patch.object(archive, "verify_bundle") as verify, \
             mock.patch.object(archive.subprocess, "run", side_effect=self.fake_ditto):
            result = archive.build_zip(self.source, self.output, "macos-review")
        self.assertEqual(result.read_bytes(), b"native ZIP")
        self.assertEqual(verify.call_count, 2)
        self.assertEqual(verify.call_args_list[0].args[0], self.source / "KiCad Forge.app")
        self.assertEqual(verify.call_args_list[1].args[0].parent.name, "roundtrip")

    def test_bad_extracted_signature_keeps_previous_archive(self):
        self.output.mkdir()
        previous = self.output / "macos-review.zip"
        previous.write_bytes(b"previous archive")
        with mock.patch.object(archive, "verify_bundle", side_effect=[None, RuntimeError("broken signature")]), \
             mock.patch.object(archive.subprocess, "run", side_effect=self.fake_ditto):
            with self.assertRaisesRegex(RuntimeError, "broken signature"):
                archive.build_zip(self.source, self.output, "macos-review")
        self.assertEqual(previous.read_bytes(), b"previous archive")

    def test_failed_compressor_keeps_previous_archive(self):
        self.output.mkdir()
        previous = self.output / "macos-review.zip"
        previous.write_bytes(b"previous archive")
        with mock.patch.object(archive, "verify_bundle"), \
             mock.patch.object(archive.subprocess, "run", side_effect=subprocess.CalledProcessError(1, "ditto")):
            with self.assertRaises(subprocess.CalledProcessError):
                archive.build_zip(self.source, self.output, "macos-review")
        self.assertEqual(previous.read_bytes(), b"previous archive")

    def test_names_and_overlapping_outputs_are_rejected(self):
        with mock.patch.object(archive, "verify_bundle"), mock.patch.object(archive.subprocess, "run") as run:
            for name in ("../escape", "review.zip", "bad/name"):
                with self.assertRaises(ValueError):
                    archive.build_zip(self.source, self.output, name)
            with self.assertRaises(ValueError):
                archive.build_zip(self.source, self.source / "output", "review")
            run.assert_not_called()


if __name__ == "__main__":
    unittest.main()
