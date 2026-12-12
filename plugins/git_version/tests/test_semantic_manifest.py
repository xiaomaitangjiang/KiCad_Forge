import json
import os
import subprocess
import sys
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PLUGIN_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if PLUGIN_DIR not in sys.path:
    sys.path.insert(0, PLUGIN_DIR)

from git_fixture import GitFixture
from manifest import canonical_hash, normalize_manifest, semantic_diff
import plugin


def symbol(**overrides):
    value = {
        "uuid": "s1", "library_id": "lib1", "library_name": "Device",
        "library_source_key": "device", "name": "R1", "footprint_ref": "R:0402",
        "footprint_uuid": "f1", "kf_id": "KF1", "pre_kf_id": "",
        "component_type_id": "resistor", "package_type_id": "0402",
        "pins": [{"number": "1", "name": "~", "electrical_type": "passive"}],
        "properties": {"Value": "10k"},
    }
    value.update(overrides)
    return value


def manifest(symbols=None, footprints=None, models=None, libraries=None):
    return {
        "manifest_version": 1,
        "root": "D:/repo",
        "libraries": libraries if libraries is not None else [
            {"id": "lib1", "name": "Device", "source_key": "device"}],
        "symbols": symbols if symbols is not None else [symbol()],
        "footprints": footprints if footprints is not None else [
            {"uuid": "f1", "name": "0402", "library": "R", "pad_count": 2,
             "pads": [{"number": "1", "type": "smd", "shape": "rect", "x": 0,
                       "y": 0, "width": 1, "height": 1, "drill": 0}],
             "models": []}],
        "models": models if models is not None else [],
    }


def api_payload(name="R1", pins=None, value="10k"):
    return {
        "ok": True,
        "root": "",
        "manifest_version": 1,
        "libraries": [{"id": "lib1", "name": "Device", "source_key": "device"}],
        "symbols": [{
            "uuid": "s1", "library_id": "lib1", "library_name": "Device",
            "library_source_key": "device", "name": name,
            "footprint_ref": "R:0402", "footprint_uuid": "f1",
            "kf_id": "KF1", "pre_kf_id": "",
            "component_type_id": "resistor", "package_type_id": "0402",
            "pins": pins or [{"number": "1", "name": "~", "electrical_type": "passive"}],
            "properties": {"Value": value},
        }],
        "footprints": [{
            "uuid": "f1", "name": "0402", "library": "R", "pad_count": 1,
            "pads": [{"number": "1", "type": "smd", "shape": "rect", "x": 0,
                      "y": 0, "width": 1, "height": 1, "drill": 0}],
        }],
        "models": [],
    }


class CanonicalHashTest(unittest.TestCase):
    def test_key_order_does_not_change_hash(self):
        self.assertEqual(canonical_hash({"a": 1, "b": [2]}),
                         canonical_hash({"b": [2], "a": 1}))


class NormalizeManifestTest(unittest.TestCase):
    def test_hash_and_model_digest_are_stable_and_root_is_dropped(self):
        with tempfile.TemporaryDirectory() as directory:
            model_path = os.path.join(directory, "part.step")
            with open(model_path, "wb") as handle:
                handle.write(b"solid")
            data = manifest(models=[{"path": "part.step", "sha256": None}])
            normalized = normalize_manifest(data, directory)
            self.assertNotIn("root", normalized)
            self.assertEqual(normalized["manifest_version"], 1)
            self.assertIsNotNone(normalized["symbols"][0]["content_sha256"])
            self.assertEqual(len(normalized["models"][0]["sha256"]), 64)
            self.assertEqual(normalized, normalize_manifest(data, directory))

    def test_missing_model_file_hashes_to_null(self):
        with tempfile.TemporaryDirectory() as directory:
            data = manifest(models=[{"path": "missing.step"}])
            normalized = normalize_manifest(data, directory)
            self.assertIsNone(normalized["models"][0]["sha256"])


class SemanticDiffTest(unittest.TestCase):
    def test_no_changes(self):
        self.assertEqual(semantic_diff(manifest(), manifest()),
                         ["工作区与 HEAD 清单一致（无语义变化）。"])

    def test_added_and_removed_symbols(self):
        old = manifest(symbols=[symbol()])
        new = manifest(symbols=[symbol(uuid="s2", name="C1")])
        text = "\n".join(semantic_diff(old, new))
        self.assertIn("符号: +1 / -1", text)
        self.assertIn("+ Device:C1", text)
        self.assertIn("- Device:R1", text)

    def test_pin_property_and_footprint_changes(self):
        old = manifest()
        changed = symbol(
            pins=[{"number": "1", "name": "~", "electrical_type": "passive"},
                  {"number": "2", "name": "VCC", "electrical_type": "power_in"}],
            properties={"Value": "12k"})
        text = "\n".join(semantic_diff(old, manifest(symbols=[changed])))
        self.assertIn("引脚: +1 / -0", text)
        self.assertIn("+ 引脚 2", text)
        self.assertIn("属性: +0 / -0 / ~1", text)
        self.assertIn("Value: 10k → 12k", text)

    def test_pad_and_model_hash_changes(self):
        old = manifest(models=[{"path": "part.step", "sha256": "a"}])
        new_footprint = {
            "uuid": "f1", "name": "0402", "library": "R", "pad_count": 2,
            "pads": [{"number": "1", "type": "smd", "shape": "rect", "x": 0,
                      "y": 0, "width": 2, "height": 1, "drill": 0}],
            "models": []}
        new = manifest(footprints=[new_footprint],
                       models=[{"path": "part.step", "sha256": "b"}])
        text = "\n".join(semantic_diff(old, new))
        self.assertIn("焊盘: +0 / -0 / ~1", text)
        self.assertIn("~ 焊盘 1", text)
        self.assertIn("3D 模型: +0 / -0 / ~1", text)
        self.assertIn("~ part.step", text)

    def test_library_and_footprint_additions(self):
        old = manifest(libraries=[], footprints=[])
        text = "\n".join(semantic_diff(old, manifest()))
        self.assertIn("元件库: +1 / -0", text)
        self.assertIn("封装: +1 / -0", text)


class PluginManifestFlowTest(unittest.TestCase):
    def setUp(self):
        self.repo = GitFixture()
        self.addCleanup(self.repo.close)
        self.lib = self.repo.path
        self.original = plugin._api_manifest

    def tearDown(self):
        plugin._api_manifest = self.original

    def test_commit_writes_manifest_and_diff_is_semantic(self):
        plugin._api_manifest = lambda root, target: (api_payload(), None)
        init = plugin.do_init(self.lib)
        self.assertTrue(init["ok"], init)
        self.assertTrue(init["committed"], init)
        manifest_path = os.path.join(self.lib, ".kforge", "manifest.json")
        self.assertTrue(os.path.isfile(manifest_path))
        with open(manifest_path, encoding="utf-8") as handle:
            first = json.load(handle)
        self.assertEqual(first["symbols"][0]["name"], "R1")
        self.assertIn("content_sha256", first["symbols"][0])

        changed = api_payload(pins=[
            {"number": "1", "name": "~", "electrical_type": "passive"},
            {"number": "2", "name": "VCC", "electrical_type": "power_in"}],
            value="12k")
        plugin._api_manifest = lambda root, target: (changed, None)
        result = plugin.do_diff(self.lib)
        self.assertTrue(result["ok"], result)
        self.assertIn("语义差异", result["output"])
        self.assertIn("引脚: +1", result["output"])
        self.assertIn("Value: 10k → 12k", result["output"])

        commit = plugin.do_commit(self.lib, "KF: test")
        self.assertTrue(commit["ok"], commit)
        self.assertTrue(commit["manifest"], commit)
        shown = subprocess.run([plugin.GIT_EXECUTABLE, "show", "HEAD:.kforge/manifest.json"],
                               cwd=self.lib, check=True, capture_output=True, text=True).stdout
        committed = json.loads(shown)
        self.assertEqual(committed["symbols"][0]["properties"]["Value"], "12k")
        self.assertEqual(plugin.do_diff(self.lib)["output"].splitlines()[0],
                         "=== 语义差异（HEAD 清单 ↔ 当前工作区） ===")
        self.assertIn("一致", plugin.do_diff(self.lib)["output"])

    def test_api_failure_falls_back_to_raw_diff(self):
        plugin._api_manifest = lambda root, target: (None, "offline")
        commit = plugin.do_commit(self.lib, "KF: first")
        self.assertFalse(commit["manifest"])
        self.assertIn("offline", commit.get("note", ""))

    def test_http_api_contract_writes_manifest(self):
        received = []

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                received.append((self.path, json.loads(self.rfile.read(length))))
                data = json.dumps(api_payload()).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, *args):
                pass

        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        previous = os.environ.get("KFORGE_API_URL")
        os.environ["KFORGE_API_URL"] = f"http://127.0.0.1:{server.server_address[1]}"
        self.addCleanup(lambda: os.environ.__setitem__("KFORGE_API_URL", previous)
                        if previous is not None else os.environ.pop("KFORGE_API_URL", None))

        result = plugin.do_init(self.lib)
        self.assertTrue(result["ok"], result)
        self.assertTrue(result["manifest"], result)
        self.assertEqual(received[0][0], "/api/library-manifest")
        self.assertEqual(received[0][1], {"root": self.lib, "target": self.lib})
        with open(os.path.join(self.lib, ".kforge", "manifest.json"), encoding="utf-8") as handle:
            committed = json.load(handle)
        self.assertEqual(committed["symbols"][0]["name"], "R1")
        self.assertIn("content_sha256", committed["symbols"][0])

    def test_cli_round_trip_and_missing_repository_error(self):
        with tempfile.TemporaryDirectory(prefix="KiCad Forge git ") as tmp:
            env = os.environ.copy()
            env.update({
                "PYTHONUTF8": "1",
                "GIT_CONFIG_NOSYSTEM": "1",
                "GIT_CONFIG_GLOBAL": os.devnull,
                "GIT_AUTHOR_NAME": "KiCad Forge CI",
                "GIT_AUTHOR_EMAIL": "ci@example.invalid",
                "GIT_COMMITTER_NAME": "KiCad Forge CI",
                "GIT_COMMITTER_EMAIL": "ci@example.invalid",
            })

            def invoke(action, arguments):
                res = subprocess.run(
                    [sys.executable, os.path.join(PLUGIN_DIR, "plugin.py"), action, json.dumps(arguments)],
                    cwd=tmp, env=env, capture_output=True, encoding="utf-8", timeout=30)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                return json.loads(res.stdout)

            library = os.path.join(tmp, "test library.kicad_sym")
            with open(library, "w", encoding="utf-8") as handle:
                handle.write('(kicad_symbol_lib (version 20231120))\n')
            args = {"target_library": library}
            self.assertTrue(invoke("init", args)["ok"])
            self.assertIn("KF: initial commit", invoke("history", args)["output"])
            with open(library, "w", encoding="utf-8") as handle:
                handle.write('(kicad_symbol_lib (version 20231120) (symbol "CI"))\n')
            self.assertIn("test library.kicad_sym", invoke("diff", args)["output"])
            self.assertTrue(invoke("commit", {**args, "message": "CI update"})["ok"])
            self.assertIn("CI update", invoke("history", args)["output"])
            self.assertIn("Working tree clean", invoke("diff", args)["output"])

            with tempfile.TemporaryDirectory(prefix="KiCad Forge no git ") as empty_dir:
                missing = invoke("commit", {"target_library": os.path.join(empty_dir, "not a repo.kicad_sym")})
                self.assertFalse(missing["ok"])
                self.assertIn("No Git repository", missing["error"])


if __name__ == "__main__":
    unittest.main()
