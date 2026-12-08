"""Exercise the packaged CLI against an isolated KiForge host and HTTP failure fixtures."""

import argparse
from contextlib import closing, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile
from threading import Thread
import time
from urllib.parse import parse_qs, urlencode, urlsplit
import urllib.request
from uuid import uuid4

if __package__:
    from .app_version import read_version
    from .smoke_test import request_json, require, wait_for_application
    from .stage_distribution import cli_executable
else:
    from app_version import read_version
    from smoke_test import request_json, require, wait_for_application
    from stage_distribution import cli_executable


def invoke(cli, *args, expected=0, code=None, stdin=None):
    process = subprocess.run([str(cli), *args], input=stdin, capture_output=True, timeout=25)
    stdout = process.stdout.decode("utf-8")
    require(len(stdout.splitlines()) == 1 and stdout.endswith("\n"),
            f"{args}: expected one JSON line, got {stdout!r}")
    value = json.loads(stdout)
    require(process.returncode == expected and value["schema_version"] == 1
            and value["ok"] is (expected == 0),
            f"{args}: exit {process.returncode}, expected {expected}: {value!r} {process.stderr!r}")
    if expected != 0:
        require(value["error"]["code"] == code if code else bool(value["error"]["code"]),
                f"{args}: wrong error code: {value}")
        return value["error"]
    return value["data"]


@contextmanager
def server(respond):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            status, data = respond(urlsplit(self.path))
            self.send_response(status)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            try:
                self.wfile.write(data)
            except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
                pass  # Expected in the timeout case.

        def log_message(self, *_):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as http:
        worker = Thread(target=http.serve_forever)
        worker.start()
        try:
            yield http.server_port
        finally:
            http.shutdown()
            worker.join(timeout=5)


def check_failures(cli):
    query = "电阻 A+B & 50%"
    identifier = str(uuid4())
    other = str(uuid4())

    def respond(url):
        if url.path.endswith("/search"):
            value = parse_qs(url.query).get("q", ["wrong"])[0]
            return 200, json.dumps([{"id": identifier, "name": value, "score": 1},
                                    {"id": other, "name": value, "score": 1}]).encode()
        if url.path == "/api/status":
            time.sleep(0.2)
            return 200, b"{}"
        if url.path == "/api/component-types":
            return 200, b"invalid-json"
        return 500, b'{"error":"database failure"}'

    with server(respond) as port:
        endpoint = f"http://127.0.0.1:{port}"
        items = invoke(cli, "--endpoint", endpoint, "symbol", "search", query)["items"]
        require(len(items) == 2 and all(row["name"] == query for row in items)
                and {row["id"] for row in items} == {identifier, other},
                "Query encoding or same-name symbol identity was lost")
        invoke(cli, "--endpoint", endpoint, "type", "list", expected=5, code="invalid_response")
        invoke(cli, "--endpoint", endpoint, "library", "list", expected=5, code="request_failed")
        invoke(cli, "--endpoint", endpoint, "--timeout-ms", "30", "status", expected=4, code="timeout")
    invoke(cli, "--endpoint", endpoint, "type", "list", expected=4, code="host_unavailable")
    invoke(cli, "symbol", "show", "not-a-uuid", expected=2, code="invalid_arguments")
    invoke(cli, "symbol", "search", "x", "--limit", "0", expected=2, code="invalid_arguments")
    invoke(cli, "git", "commit", "--target-library", ".", expected=2, code="invalid_arguments")
    invoke(cli, "lcsc", "import", "C1", expected=2, code="invalid_arguments")


def git(repo, *args):
    return subprocess.run(["git", "-C", str(repo), *args], check=True, capture_output=True,
                          text=True, timeout=10).stdout.strip()


def prepare_lcsc_fixture(bundle, marker):
    plugin = bundle / "plugins/lcsc_import/plugin.py"
    source = plugin.read_text(encoding="utf-8")
    entry = 'if __name__ == "__main__":'
    marker_literal = repr(str(marker))
    fixture = f'''
def prepare(lcsc_id, output_dir):
    from pathlib import Path
    Path({marker_literal}).write_text(output_dir, encoding="utf-8")
    (Path(output_dir) / "fixture.kicad_sym").write_text("(kicad_symbol_lib)", encoding="utf-8")
    return {{"ok": True, "symbol_names": ["CLI_Test"], "footprint_name": "CLI_Footprint"}}

'''
    require(source.count(entry) == 1, "LCSC fixture cannot locate the plugin entry point")
    plugin.write_text(source.replace(entry, fixture + entry), encoding="utf-8")


def check_discovery(cli, bundle, origin, instance):
    run = bundle / "data/run"
    file = run / (instance + ".json")
    deadline = time.monotonic() + 5
    while not file.is_file() and time.monotonic() < deadline:
        time.sleep(0.05)
    require(file.is_file(), "Host did not publish an instance record")
    stale_id = uuid4().hex
    stale = run / (stale_id + ".json")
    stale.write_text(json.dumps({"instance_id": stale_id, "port": urlsplit(origin).port}), encoding="utf-8")
    require(invoke(cli, "status")["instance_id"] == instance,
            "Instance discovery did not ignore a stale record on a reused port")
    peer_id = uuid4().hex
    peer = run / (peer_id + ".json")
    with server(lambda _: (200, json.dumps({"instance_id": peer_id}).encode())) as port:
        peer.write_text(json.dumps({"instance_id": peer_id, "port": port}), encoding="utf-8")
        invoke(cli, "status", expected=4, code="ambiguous_instance")
        require(invoke(cli, "--endpoint", origin, "status")["instance_id"] == instance,
                "Explicit endpoint did not override discovery")
    peer.unlink()
    stale.unlink()
    return file


def check_queries(cli, bundle, origin, opener, marker):
    symbol_name = "CLI_电阻"
    fixture = bundle / "library with spaces"
    symbols = fixture / "symbols"
    symbols.mkdir(parents=True)
    library = symbols / "test.kicad_sym"
    library.write_text(f'''(kicad_symbol_lib (version 20231120) (generator cli_smoke)
      (symbol "{symbol_name}"
        (property "Reference" "R" (at 0 2 0) (effects (font (size 1 1))))
        (property "Value" "{symbol_name}" (at 0 -2 0) (effects (font (size 1 1))))
        (symbol "{symbol_name}_0_1"
          (rectangle (start -1 1) (end 1 -1) (stroke (width 0) (type default)) (fill (type none))))))
''', encoding="utf-8")
    footprint = fixture / "CLI_Footprint.kicad_mod"
    footprint.write_text('''(footprint "CLI_Footprint" (version 20240108) (generator cli_smoke) (layer "F.Cu")
      (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu" "F.Paste" "F.Mask")))
''', encoding="utf-8")
    model = fixture / "CLI_Model.step"
    model.write_text("ISO-10303-21;\nEND-ISO-10303-21;\n", encoding="utf-8")
    package = request_json(opener, origin, "/api/component-libraries",
                           {"action": "add", "name": "CLI smoke", "symbol_path": str(symbols),
                            "footprint_path": str(fixture)})["library"]
    imported = request_json(opener, origin, "/api/import?" + urlencode({"dir": str(symbols)}), {})
    require(imported.get("ok") is True, "Could not import CLI symbol fixture: " + str(imported))

    fp_id = str(uuid4())
    model_id = str(uuid4())
    database = bundle / "data/meta.db"
    with closing(sqlite3.connect(database)) as db, db:
        db.execute("INSERT INTO footprints(id, name, library_path, pad_count) VALUES (?, ?, ?, 1)",
                   (fp_id, "CLI_Footprint", str(footprint)))
        db.execute("INSERT INTO models_3d(id, file_path) VALUES (?, ?)", (model_id, str(model)))

    git(fixture, "init", "-q")
    git(fixture, "config", "diff.autoRefreshIndex", "true")
    git(fixture, "add", "--", library.relative_to(fixture).as_posix(), footprint.name)
    git(fixture, "-c", "user.name=CLI smoke", "-c", "user.email=cli@example.invalid",
        "commit", "-qm", "Fixture")
    oid = git(fixture, "rev-parse", "HEAD")
    with library.open("a", encoding="utf-8") as output:
        output.write("\n")
    touched = footprint.stat()
    os.utime(footprint, ns=(touched.st_atime_ns, touched.st_mtime_ns + 2_000_000_000))
    index = fixture / ".git/index"
    settings = bundle / "data/config.json"
    snapshot_files = [library, footprint, model, index, fixture / ".git/HEAD", settings]
    snapshot_files.extend((bundle / "config").glob("*.json"))
    def file_contents():
        return {path: path.read_bytes() if path.is_file() else None for path in snapshot_files}

    before = file_contents()
    with closing(sqlite3.connect(database)) as db:
        before_db = tuple(db.iterdump())

    def run(*args, **kwargs):
        return invoke(cli, "--endpoint", origin, "--timeout-ms", "18000", *args, **kwargs)

    match = run("symbol", "search", symbol_name, "--json")["items"]
    require(len(match) == 1 and match[0]["name"] == symbol_name, "Could not find imported Unicode symbol")
    symbol_id = match[0]["id"]
    require(run("symbol", "show", symbol_id)["symbol"]["id"] == symbol_id, "Symbol detail changed identity")
    require(run("symbol", "list", "--ids", "--limit", "1")["ids"] == [symbol_id], "Symbol ID page failed")
    require(run("symbol", "list", "--limit", "1", "--offset", "1")["items"] == [], "Invalid symbol offset")
    require(run("symbol", "search", "absent CLI symbol")["items"] == [], "Expected an empty search")
    run("symbol", "show", str(uuid4()), expected=3, code="symbol_not_found")
    verified = run("symbol", "verify-selection", "--input", "-",
                   stdin=json.dumps({"query": {}, "ids": [symbol_id]}).encode())
    require(verified["matched_ids"] == [symbol_id], "Selection verification failed")
    exported = run("symbol", "export", symbol_id)
    require(exported["items"][0]["uuid"] == symbol_id, "Exported symbol changed identity")
    require(run("footprint", "search", "CLI_Footprint")["items"][0]["id"] == fp_id, "Footprint search failed")
    require(run("model", "search", "CLI_Model")["items"][0]["id"] == model_id, "3D model search failed")
    require(run("footprint", "list")["items"][0]["id"] == fp_id, "Footprint list failed")
    for command in (("app", "info"), ("import", "status"), ("library", "list"), ("library", "check"),
                    ("library", "suggest-matches"), ("symbol", "suggest-matches", symbol_id),
                    ("symbol", "binding", symbol_id), ("type", "list"), ("type", "rules"),
                    ("plugin", "list"), ("plugin", "diagnostics"), ("plugin", "state", "com.kicad_forge.git_version")):
        run(*command)
    packages = run("library", "packages")["items"]
    require(any(item["id"] == package["id"] for item in packages), "CLI fixture package is missing")
    children = run("library", "sublibraries", package["id"])["libraries"]
    require(any(item["path"] == library.name for item in children), "CLI fixture sublibrary is missing")
    run("library", "manifest", "--root", str(fixture), "--target", str(fixture))
    preview = run("type", "preview", "--input", "-", stdin=b'{"sample":{"reference":"R?"}}')
    require(preview["mode"] == "sample", "Matching preview failed")
    scan = run("symbol", "duplicates", "scan")
    require(run("symbol", "duplicates", "page", str(scan["scan_id"]))["groups"] == scan["groups"],
            "Duplicate scan page lost its scan")
    run("symbol", "duplicates", "page", "999999", expected=5, code="scan_expired")
    require("<svg" in run("symbol", "graphics", symbol_id)["svg"], "Symbol render did not return SVG")
    require("<svg" in run("footprint", "graphics", fp_id)["svg"], "Footprint render did not return SVG")
    run("graphics", "diff", "symbol-lib", str(library), str(library))
    run("graphics", "diff", "symbol", str(library), str(library),
        "--before-symbol", symbol_name, "--after-symbol", symbol_name)
    run("graphics", "diff", "footprint", str(footprint), str(footprint))

    for command in (("status",), ("history",), ("show", oid), ("diff",)):
        options = ("--limit", "500") if command[0] == "history" else ()
        result = run("git", *command, *options, "--target-library", str(fixture))
        require(result["result"]["ok"] is True, f"Git query failed: {result}")
        require(index.read_bytes() == before[index], f"Git {command[0]} refreshed the index")
    require(git(fixture, "rev-parse", "HEAD") == oid, "Git queries changed the repository HEAD")
    task = run("lcsc", "analyze", "C123")
    require(task["result"]["lcsc_id"] == "C123", "LCSC analysis did not use the offline fixture")
    require(not Path(marker.read_text(encoding="utf-8")).exists(), "LCSC temp directory was not removed")
    require(run("task", "show", task["task_id"])["state"] == "succeeded", "Task result was not read back")
    run("lcsc", "analyze", "invalid", expected=5, code="task_failed")
    history = run("task", "list", "--plugin", "com.kicad_forge.lcsc_import")["tasks"]
    failed = next(row for row in history if row["state"] == "failed")
    require(run("task", "show", failed["task_id"])["state"] == "failed", "Failed task turned into a query error")
    run("task", "show", str(uuid4()), expected=3, code="task_not_found")
    run("import", "operation", str(uuid4()), expected=3, code="operation_not_found")

    require(before == file_contents(), "Read command changed source, settings or Git files")
    with closing(sqlite3.connect(database)) as db:
        require(before_db == tuple(db.iterdump()), "Read command changed database business rows")

    # The disposable fixture is about to shut down. Break repository reads to
    # ensure a database error cannot look like a successful empty result.
    with closing(sqlite3.connect(database)) as db, db:
        db.execute("ALTER TABLE footprints RENAME TO unavailable_footprints")
        db.execute("ALTER TABLE component_libraries RENAME TO unavailable_packages")
    for name in ("list", "packages", "check", "suggest-matches"):
        run("library", name, expected=5, code="request_failed")


def smoke_cli(binary, log_dir):
    binary = binary.resolve(strict=True)
    log_dir.mkdir(parents=True, exist_ok=True)
    log = log_dir.resolve() / "kiforge-cli-host.log"
    with tempfile.TemporaryDirectory(prefix="KiForge CLI smoke ") as temporary:
        bundle = Path(temporary).resolve() / "relocated application"
        shutil.copytree(binary.parent, bundle)
        require((bundle / "data").is_dir() and not any((bundle / "data").iterdir()),
                "Use a packaged build with an empty data directory")
        cli = bundle / cli_executable("mingw" if os.name == "nt" else "linux")
        for flag in ("--help", "--version"):
            output = subprocess.run([str(cli), flag], check=True, capture_output=True, timeout=5)
            require(b"kiforge-cli" in output.stdout, f"{flag} did not identify the CLI")
            if flag == "--version":
                require(output.stdout.decode().strip() == "kiforge-cli " + read_version(),
                        "Packaged CLI version differs from VERSION")
        invoke(cli, "status", expected=4, code="host_unavailable")
        check_failures(cli)
        marker = bundle / "lcsc-temp.txt"
        prepare_lcsc_fixture(bundle, marker)
        with log.open("w", encoding="utf-8") as output:
            process = subprocess.Popen([str(bundle / binary.name), "--headless", "--no-auto-import"],
                                       cwd=bundle, stdout=output, stderr=subprocess.STDOUT)
            try:
                opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                origin = wait_for_application(process, log, opener, bundle / "data")
                instance = request_json(opener, origin, "/api/status")["instance_id"]
                record = check_discovery(cli, bundle, origin, instance)
                check_queries(cli, bundle, origin, opener, marker)
                request_json(opener, origin, "/api/bye", {})
                require(process.wait(timeout=15) == 0 and not record.exists(),
                        "Host exit did not clean its instance registration")
                invoke(cli, "status", expected=4, code="host_unavailable")
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=10)
    print("CLI smoke passed: queries, exports, graphics, Git, offline LCSC, errors and instance discovery")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--log-dir", type=Path, default=Path("test-results"))
    args = parser.parse_args()
    smoke_cli(args.binary, args.log_dir)
