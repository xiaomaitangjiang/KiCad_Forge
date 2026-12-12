"""LCSC plugin workflow, staging contract, and offline CLI entry-point tests."""

import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
PLUGINS = Path(HERE).resolve().parents[1] / "plugins"
PLUGIN_PATH = str(PLUGINS / "lcsc_import" / "plugin.py")


def load_plugin(module_name="lcsc_import_plugin_test"):
    spec = importlib.util.spec_from_file_location(module_name, PLUGIN_PATH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def symbol_block(name):
    return ('(symbol "%s"\n'
            '  (property "Reference" "U" (at 0 5.08 0))\n'
            '  (property "Value" "%s" (at 0 2.54 0)))') % (name, name)


class PrepareSpy:
    def __init__(self, blocks=None, footprint_name="SOT-23", model_name="", fail=None,
                 footprint_text=None):
        self.calls = []
        self.blocks = blocks if blocks is not None else [("C123", symbol_block("C123"))]
        self.footprint_name = footprint_name
        self.model_name = model_name
        self.fail = fail
        self.footprint_text = footprint_text

    def __call__(self, lcsc_id, output_dir):
        self.calls.append((lcsc_id, output_dir))
        self.output_dir = output_dir
        if self.fail:
            return {"ok": False, "error": self.fail}
        os.makedirs(output_dir, exist_ok=True)
        if self.footprint_text is not None:
            with open(os.path.join(output_dir, "converter-output.kicad_mod"), "w",
                      encoding="utf-8") as handle:
                handle.write(self.footprint_text)
        return {"ok": True, "output_dir": output_dir,
                "symbol_names": [name for name, _ in self.blocks],
                "footprint_name": self.footprint_name, "model_name": self.model_name,
                "blocks": self.blocks}


class PluginCliEntryTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="KiCad Forge plugin ")
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.env = os.environ.copy()
        self.env["PYTHONUTF8"] = "1"

    def invoke(self, plugin, action, arguments=None, expected_exit=0):
        result = subprocess.run(
            [sys.executable, str(PLUGINS / plugin / "plugin.py"), action,
             json.dumps(arguments or {})], cwd=self.directory, env=self.env,
            capture_output=True, encoding="utf-8", timeout=30)
        self.assertEqual(result.returncode, expected_exit, result.stdout + result.stderr)
        return json.loads(result.stdout)

    def test_manifest_info_entry_points(self):
        for plugin in ("git_version", "lcsc_import"):
            with self.subTest(plugin=plugin):
                manifest = json.loads((PLUGINS / plugin / "manifest.json").read_text(encoding="utf-8"))
                self.assertEqual(self.invoke(plugin, "info")["id"], manifest["id"])

    def test_lcsc_requires_host_staging_protocol_without_network(self):
        result = self.invoke("lcsc_import", "import", {"lcsc_id": "C37593"}, expected_exit=1)
        self.assertFalse(result["ok"])
        self.assertIn("staged-import-v1 staging_dir", result["error"])

    def test_lcsc_legacy_target_argument_never_writes_the_library(self):
        target = self.directory / "target library.kicad_sym"
        original = '(kicad_symbol_lib (version 20231120) (symbol "Existing"))\n'
        target.write_text(original, encoding="utf-8")
        result = self.invoke("lcsc_import", "import", {
            "lcsc_id": "C37593", "target_library": str(target)}, expected_exit=1)
        self.assertFalse(result["ok"])
        self.assertEqual(target.read_text(encoding="utf-8"), original)
        self.assertFalse(target.with_suffix(".pretty").exists())


class NormalizeLcscId(unittest.TestCase):
    def test_canonical_forms(self):
        plugin = load_plugin()
        self.assertEqual(plugin.normalize_lcsc_id("C123"), "C123")
        self.assertEqual(plugin.normalize_lcsc_id(" c123 "), "C123")
        self.assertEqual(plugin.normalize_lcsc_id("123"), "C123")
        self.assertEqual(plugin.normalize_lcsc_id("\tC2681684\n"), "C2681684")

    def test_rejects_empty_path_like_and_mixed_numbers(self):
        plugin = load_plugin()
        for bad in ["", "   ", "C", "CX", "C12A3", "12A3", "../C123", "C12/3",
                    "C:\\temp\\C1", "C 123", "C-123", "C123.kicad_sym", None, 123]:
            with self.assertRaises(ValueError, msg="accepted %r" % (bad,)):
                plugin.normalize_lcsc_id(bad)


class AnalyzeFlow(unittest.TestCase):
    def test_analyze_needs_no_target_library_and_normalizes_the_id(self):
        plugin = load_plugin()
        spy = PrepareSpy([("C123", symbol_block("C123"))])
        plugin.prepare = spy
        plugin.search_host_footprints = lambda near, limit=50: ([], "")

        result = plugin.analyze(" c123 ")
        self.assertTrue(result.get("ok"), result)
        self.assertEqual(result["lcsc_id"], "C123")
        self.assertEqual(len(spy.calls), 1)
        self.assertEqual(spy.calls[0][0], "C123")
        self.assertEqual(result["symbol_names"], ["C123"])
        self.assertEqual(result["footprint_name"], "SOT-23")
        self.assertEqual(result["candidates"], [])

    def test_analyze_rejects_an_invalid_id_before_touching_disk(self):
        plugin = load_plugin()
        spy = PrepareSpy(fail="must not be called")
        plugin.prepare = spy
        with tempfile.TemporaryDirectory() as tmp:
            plugin.FETCHED_DIR = tmp
            result = plugin.analyze(" ../../etc/passwd ")
            self.assertFalse(result.get("ok"), result)
            self.assertIn("invalid", result["error"].lower())
            self.assertEqual(spy.calls, [])
            self.assertEqual(os.listdir(tmp), [])

    def test_analyze_keeps_every_candidate_including_same_named_uuids(self):
        plugin = load_plugin()
        plugin.prepare = PrepareSpy()
        candidates = [
            {"id": "11111111-1111", "name": "SOT-23", "library": "Package_A",
             "score": 0.91, "pad_count": 3},
            {"id": "22222222-2222", "name": "SOT-23", "library": "Package_B",
             "score": 0.88, "pad_count": 6},
            {"id": "33333333-3333", "name": "SOT-23", "library": "Package_C",
             "score": 0.4, "pad_count": 3},
        ]
        plugin.search_host_footprints = lambda near, limit=50: (list(candidates), "")

        result = plugin.analyze("C1")
        self.assertTrue(result.get("ok"), result)
        self.assertEqual(result["candidates"], candidates)
        self.assertEqual(result.get("warning", ""), "")

    def test_analyze_reports_a_query_failure_as_warning_not_as_no_match(self):
        plugin = load_plugin()
        plugin.prepare = PrepareSpy()
        plugin.search_host_footprints = lambda near, limit=50: (
            [], "host footprint search failed: connection refused")

        result = plugin.analyze("C1")
        self.assertTrue(result.get("ok"), result)
        self.assertEqual(result["candidates"], [])
        self.assertIn("connection refused", result["warning"])
        self.assertNotEqual(result.get("warning", ""), "")

    def test_analyze_never_reports_the_previous_result_after_a_failure(self):
        plugin = load_plugin()
        plugin.prepare = PrepareSpy([("C5", symbol_block("C5"))])
        plugin.search_host_footprints = lambda near, limit=50: (
            [{"id": "u1", "name": "SOT-23", "library": "L", "score": 1.0, "pad_count": 3}], "")
        good = plugin.analyze("C5")
        self.assertTrue(good.get("ok"), good)
        self.assertEqual(len(good["candidates"]), 1)

        plugin.prepare = PrepareSpy(fail="easyeda2kicad failed (exit 1): boom")
        bad = plugin.analyze("C5")
        self.assertFalse(bad.get("ok"), bad)
        self.assertIn("boom", bad["error"])
        self.assertNotIn("candidates", bad)
        self.assertNotIn("symbol_names", bad)

    def test_analyze_uses_a_fresh_temporary_directory_every_time(self):
        plugin = load_plugin()
        spy = PrepareSpy()
        plugin.prepare = spy
        plugin.search_host_footprints = lambda near, limit=50: ([], "")

        self.assertTrue(plugin.analyze("C7").get("ok"))
        self.assertTrue(plugin.analyze("C7").get("ok"))
        self.assertEqual(len(spy.calls), 2)
        first_dir, second_dir = spy.calls[0][1], spy.calls[1][1]
        self.assertNotEqual(first_dir, second_dir)
        plugin_root = os.path.dirname(PLUGIN_PATH)
        for work_dir in (first_dir, second_dir):
            self.assertFalse(os.path.abspath(work_dir).startswith(os.path.abspath(plugin_root)))
            self.assertFalse(os.path.exists(work_dir))

    def test_analyze_survives_a_missing_host_api_and_says_so(self):
        plugin = load_plugin()
        plugin.prepare = PrepareSpy()
        original = os.environ.pop("KFORGE_API_URL", None)
        try:
            result = plugin.analyze("C9")
        finally:
            if original is not None:
                os.environ["KFORGE_API_URL"] = original
        self.assertTrue(result.get("ok"), result)
        self.assertEqual(result["candidates"], [])
        self.assertNotEqual(result.get("warning", ""), "")


class HostSearchContract(unittest.TestCase):
    def test_search_reports_unavailable_host_as_warning(self):
        plugin = load_plugin()
        original = os.environ.pop("KFORGE_API_URL", None)
        try:
            candidates, warning = plugin.search_host_footprints("SOT-23")
        finally:
            if original is not None:
                os.environ["KFORGE_API_URL"] = original
        self.assertEqual(candidates, [])
        self.assertNotEqual(warning, "")

    def test_search_keeps_the_full_candidate_payload(self):
        plugin = load_plugin()
        payload = [{"id": "u1", "name": "SOT-23", "library": "L", "score": 0.5, "pad_count": 3}]

        class FakeResponse:
            def __enter__(self):
                return self

            def __exit__(self, *args):
                return False

            def read(self):
                return json.dumps(payload).encode("utf-8")

        original_url = os.environ.get("KFORGE_API_URL")
        original_open = plugin.urllib.request.urlopen
        os.environ["KFORGE_API_URL"] = "http://127.0.0.1:1"
        plugin.urllib.request.urlopen = lambda url, timeout=5: FakeResponse()
        try:
            candidates, warning = plugin.search_host_footprints("SOT-23")
        finally:
            plugin.urllib.request.urlopen = original_open
            if original_url is None:
                os.environ.pop("KFORGE_API_URL", None)
            else:
                os.environ["KFORGE_API_URL"] = original_url
        self.assertEqual(candidates, payload)
        self.assertEqual(warning, "")

    def test_search_reports_a_transport_failure_as_warning(self):
        plugin = load_plugin()
        original_url = os.environ.get("KFORGE_API_URL")
        original_open = plugin.urllib.request.urlopen

        def boom(url, timeout=5):
            raise OSError("connection refused")

        os.environ["KFORGE_API_URL"] = "http://127.0.0.1:1"
        plugin.urllib.request.urlopen = boom
        try:
            candidates, warning = plugin.search_host_footprints("SOT-23")
        finally:
            plugin.urllib.request.urlopen = original_open
            if original_url is None:
                os.environ.pop("KFORGE_API_URL", None)
            else:
                os.environ["KFORGE_API_URL"] = original_url
        self.assertEqual(candidates, [])
        self.assertIn("connection refused", warning)


class PrivateRuntimeConverter(unittest.TestCase):
    def test_nested_converter_ignores_foreign_python_home_and_user_site(self):
        with tempfile.TemporaryDirectory(prefix="kforge converter runtime ") as temporary:
            root = Path(temporary)
            module = root / "converter/easyeda2kicad"
            module.mkdir(parents=True)
            (module / "__init__.py").write_text("")
            (module / "__main__.py").write_text(
                "import json,os,sys\nfrom pathlib import Path\n"
                "out=Path(sys.argv[sys.argv.index('--output')+1])\n"
                "(out/'fixture.kicad_sym').write_text('(kicad_symbol_lib (symbol \\\"Fixture\\\"))')\n"
                "(out/'probe.json').write_text(json.dumps({'home':os.environ.get('PYTHONHOME'),"
                "'no_user_site':sys.flags.no_user_site}))\n", encoding="utf-8")
            output = root / "output"
            script = ("import importlib.util,json\n"
                      f"spec=importlib.util.spec_from_file_location('lcsc', {str(Path(PLUGIN_PATH).resolve())!r})\n"
                      "plugin=importlib.util.module_from_spec(spec);spec.loader.exec_module(plugin)\n"
                      f"plugin.PLUGIN_DIR={str(module.parent)!r}\n"
                      f"print(json.dumps(plugin.prepare('C123', {str(output)!r})))\n")
            env = dict(os.environ, PYTHONHOME=str(root / "foreign-home"), PYTHONUSERBASE=str(root / "foreign-site"))
            result = subprocess.run([sys.executable, "-E", "-s", "-B", "-X", "utf8", "-c", script],
                                    env=env, check=True, capture_output=True, text=True, timeout=20)
            self.assertTrue(json.loads(result.stdout)["ok"])
            probe = json.loads((output / "probe.json").read_text())
            self.assertIsNone(probe["home"])
            self.assertEqual(probe["no_user_site"], 1)


class StagedSymbolFileNames(unittest.TestCase):
    def test_symbol_files_use_fixed_numbered_names(self):
        plugin = load_plugin("lcsc_staging_1")
        plugin.prepare = PrepareSpy([("C123", symbol_block("C123"))], footprint_name="")
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C123", staging, {"mode": "reuse"})
            self.assertTrue(result.get("ok"), result)
            with open(os.path.join(staging, "manifest.json"), encoding="utf-8") as handle:
                manifest = json.load(handle)
            self.assertEqual(manifest["symbols"], [{"name": "C123", "file": "symbol-0.kicad_sym"}])
            self.assertEqual(sorted(os.listdir(staging)), ["manifest.json", "symbol-0.kicad_sym"])
            with open(os.path.join(staging, "symbol-0.kicad_sym"), encoding="utf-8") as handle:
                self.assertIn('"C123"', handle.read())

    def test_hostile_symbol_name_never_writes_outside_staging(self):
        plugin = load_plugin("lcsc_staging_2")
        hostile = "../../escaped"
        plugin.prepare = PrepareSpy([(hostile, symbol_block(hostile))], footprint_name="")
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C1", staging, {"mode": "reuse"})
            self.assertTrue(result.get("ok"), result)
            with open(os.path.join(staging, "manifest.json"), encoding="utf-8") as handle:
                manifest = json.load(handle)
            self.assertEqual(manifest["symbols"], [{"name": hostile, "file": "symbol-0.kicad_sym"}])
            self.assertEqual(sorted(os.listdir(staging)), ["manifest.json", "symbol-0.kicad_sym"])
            self.assertFalse(os.path.exists(os.path.join(os.path.dirname(staging), "escaped.kicad_sym")))
            self.assertFalse(os.path.exists(os.path.join(os.path.dirname(tmp), "escaped.kicad_sym")))

    def test_new_footprint_uses_fixed_name_and_follows_normalized_root_node(self):
        plugin = load_plugin("lcsc_staging_3")
        plugin.prepare = PrepareSpy(
            [("U1", symbol_block("U1"))], footprint_name="SOT-23",
            footprint_text='(footprint "converter-output" (layer "F.Cu"))')
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C2", staging, {"mode": "new"})
            self.assertTrue(result.get("ok"), result)
            with open(os.path.join(staging, "manifest.json"), encoding="utf-8") as handle:
                manifest = json.load(handle)
            self.assertEqual(manifest["footprint"], {"name": "converter-output", "file": "footprint-0.kicad_mod"})
            with open(os.path.join(staging, "footprint-0.kicad_mod"), encoding="utf-8") as handle:
                self.assertIn('(footprint "converter-output"', handle.read())

        plugin.prepare = PrepareSpy(
            [("U1", symbol_block("U1"))], footprint_name="from-filename",
            footprint_text='(module easyeda2kicad:PACKAGE_BODY (layer F.Cu))')
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C4", staging, {"mode": "new"})
            self.assertTrue(result.get("ok"), result)
            with open(os.path.join(staging, "manifest.json"), encoding="utf-8") as handle:
                manifest = json.load(handle)
            self.assertEqual(manifest["footprint"], {"name": "PACKAGE_BODY", "file": "footprint-0.kicad_mod"})
            with open(os.path.join(staging, "footprint-0.kicad_mod"), encoding="utf-8") as handle:
                self.assertIn('(footprint "PACKAGE_BODY"', handle.read())


class StagedImportContract(unittest.TestCase):
    def test_staged_import_normalizes_the_part_number_before_downloading(self):
        plugin = load_plugin("lcsc_staging_4")
        spy = PrepareSpy([("C123", symbol_block("C123"))])
        plugin.prepare = spy
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import(" c123 ", staging, {"mode": "reuse"})
            self.assertTrue(result.get("ok"), result)
            self.assertEqual(spy.calls[0][0], "C123")
            with open(os.path.join(staging, "manifest.json"), encoding="utf-8") as handle:
                manifest = json.load(handle)
            self.assertEqual(manifest["lcsc_id"], "C123")

    def test_staged_import_rejects_invalid_part_number_and_unknown_mode(self):
        plugin = load_plugin("lcsc_staging_5")
        spy = PrepareSpy(fail="must not be called")
        plugin.prepare = spy
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("../evil", staging, {"mode": "new"})
            self.assertFalse(result.get("ok"), result)
            self.assertIn("invalid", result["error"].lower())
            self.assertEqual(spy.calls, [])
            self.assertFalse(os.path.exists(os.path.join(staging, "manifest.json")))

        plugin.prepare = PrepareSpy([("C1", symbol_block("C1"))])
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C1", staging, {"mode": "guess"})
            self.assertFalse(result.get("ok"), result)
            self.assertFalse(os.path.exists(os.path.join(staging, "manifest.json")))

    def test_reuse_never_writes_footprint_and_new_keeps_converted_artifact(self):
        plugin = load_plugin("lcsc_staging_6")
        plugin.prepare = PrepareSpy(
            [("C1", symbol_block("C1"))], footprint_name="SOT-23",
            footprint_text='(footprint "converter-output" (layer "F.Cu"))')
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C1", staging, {"mode": "reuse", "footprint_id": "uuid-1"})
            self.assertTrue(result.get("ok"), result)
            with open(os.path.join(staging, "manifest.json"), encoding="utf-8") as handle:
                manifest = json.load(handle)
            self.assertIsNone(manifest["footprint"])
            self.assertEqual(manifest["footprint_choice"], "reuse")
            self.assertEqual(sorted(os.listdir(staging)), ["manifest.json", "symbol-0.kicad_sym"])

        plugin.prepare = PrepareSpy(
            [("C1", symbol_block("C1"))], footprint_name="SOT-23",
            footprint_text='(module easyeda2kicad:SOT-23 (layer F.Cu))')
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C1", staging, {"mode": "new"})
            self.assertTrue(result.get("ok"), result)
            with open(os.path.join(staging, "manifest.json"), encoding="utf-8") as handle:
                manifest = json.load(handle)
            self.assertEqual(manifest["footprint"], {"name": "SOT-23", "file": "footprint-0.kicad_mod"})
            self.assertEqual(manifest["footprint_choice"], "new")
            with open(os.path.join(staging, "footprint-0.kicad_mod"), encoding="utf-8") as handle:
                self.assertIn('(footprint "SOT-23"', handle.read())

    def test_a_failed_conversion_leaves_no_manifest(self):
        plugin = load_plugin("lcsc_staging_7")
        plugin.prepare = PrepareSpy(fail="easyeda2kicad failed (exit 1): no such part")
        with tempfile.TemporaryDirectory() as tmp:
            staging = os.path.join(tmp, "staging")
            result = plugin.staged_import("C1", staging, {"mode": "new"})
            self.assertFalse(result.get("ok"), result)
            self.assertIn("no such part", result["error"])
            self.assertFalse(os.path.exists(os.path.join(staging, "manifest.json")))


if __name__ == "__main__":
    unittest.main()
