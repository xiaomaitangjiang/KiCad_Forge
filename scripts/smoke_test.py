"""Test a relocated application bundle: startup, assets, API, DB and shutdown."""

import argparse
from contextlib import ExitStack, closing
import json
import math
import os
from pathlib import Path
import re
import shutil
import sqlite3
import statistics
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


if __package__:
    from .stage_distribution import REQUIRED_LICENSES
else:
    from stage_distribution import REQUIRED_LICENSES


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def smoke_failed_startup(binary, log_dir):
    """An unopened API service must not crash after an earlier service fails."""
    binary = binary.resolve(strict=True)
    log_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="KiCad Forge failed startup ") as temp:
        bundle = Path(temp).resolve(strict=True) / "relocated application"
        shutil.copytree(binary.parent, bundle)
        # SQLite cannot open a directory as its database. Only this disposable
        # bundle is changed; the user's database and library paths are untouched.
        (bundle / "data/meta.db").mkdir()
        output = log_dir / "startup-failure-stdout.log"
        with output.open("w", encoding="utf-8") as stdout:
            result = subprocess.run(
                [str(bundle / binary.name), "--headless", "--no-auto-import"],
                cwd=bundle, stdout=stdout, stderr=subprocess.STDOUT, timeout=20)
        logs = output.read_text(encoding="utf-8", errors="replace")
        require("Database open failed:" in logs and "Launch failed:" in logs,
                "The fixture did not reach the expected database startup failure: " + logs)
        require(result.returncode == 1,
                f"Failed startup must exit with 1, got {result.returncode}: " + logs)


def request_json(opener, origin, path, payload=None):
    data = None if payload is None else json.dumps(payload).encode("utf-8")
    request = urllib.request.Request(origin + path, data=data,
                                     headers={"Content-Type": "application/json"},
                                     method="GET" if payload is None else "POST")
    with opener.open(request, timeout=5) as response:
        result = json.load(response)
    require(isinstance(result, dict), "Expected a JSON object from " + path)
    return result


def check_event_streams_and_shutdown(opener, origin, process):
    with ExitStack() as connections:
        streams = [connections.enter_context(opener.open(origin + "/api/events", timeout=15))
                   for _ in range(4)]
        for stream in streams:
            require(stream.headers.get_content_type() == "text/event-stream", "Invalid SSE content type")
            require(stream.readline() == b"retry: 1500\n" and stream.readline() == b": connected\n"
                    and stream.readline() == b"\n", "Invalid SSE handshake")
        try:
            with opener.open(origin + "/api/events", timeout=3):
                raise RuntimeError("SSE admitted a fifth connection")
        except urllib.error.HTTPError as error:
            with closing(error):
                require(error.code == 503, "SSE capacity must return 503")

        before = request_json(opener, origin, "/api/status")
        require("data_revision" in before, "Status blocked or unversioned with full SSE capacity")
        try:
            request_json(opener, origin, "/api/tasks/not-a-task/cancel", {})
            raise RuntimeError("Cancel accepted an absent task")
        except urllib.error.HTTPError as error:
            with closing(error):
                require(error.code == 404, "Cancel worker was unavailable")

        page = request_json(opener, origin, "/api/symbols?format=page&limit=10")
        require(page.get("total") == 0 and isinstance(page.get("items"), list) and "data_revision" in page,
                "Symbol page query failed with full SSE capacity: " + str(page))

        streams.pop().close()
        deadline = time.monotonic() + 2.5
        replacement = None
        while replacement is None:
            try:
                candidate = opener.open(origin + "/api/events", timeout=3)
                try:
                    require(candidate.headers.get_content_type() == "text/event-stream",
                            "Invalid replacement SSE content type")
                    require(candidate.readline() == b"retry: 1500\n" and candidate.readline() == b": connected\n"
                            and candidate.readline() == b"\n", "Invalid replacement SSE handshake")
                    replacement = connections.enter_context(candidate)
                except Exception:
                    candidate.close()
                    raise
            except urllib.error.HTTPError as error:
                with closing(error):
                    if error.code != 503 or time.monotonic() >= deadline:
                        raise RuntimeError(f"Replacement SSE slot did not reopen before deadline (HTTP {error.code})")
                time.sleep(0.05)
        streams.append(replacement)

        created = request_json(opener, origin, "/api/libraries", {"action": "create", "name": "Smoke_Events"})
        require(created.get("ok") is True, "Cannot mutate the disposable SSE test database: " + str(created))
        for stream in streams:
            event = {}
            while True:
                raw = stream.readline()
                require(raw, "SSE disconnected before the committed data event")
                line = raw.decode("utf-8").rstrip("\n")
                if not line:
                    if event.get("event") == "data.changed":
                        break
                    event.clear()
                elif ": " in line:
                    key, value = line.split(": ", 1)
                    event[key] = value
            version = json.loads(event["data"])
            require(version["instance_id"] == before["instance_id"]
                    and version["data_revision"] > before["data_revision"]
                    and event["id"].startswith(before["instance_id"] + ":"),
                    "SSE data event did not identify the commit: " + str(event))
            after = request_json(opener, origin, "/api/status")
            require(after["data_revision"] == version["data_revision"], "SSE event and GET disagree")

        require(request_json(opener, origin, "/api/bye", {}).get("ok") is True, "Shutdown request failed")
        require(process.wait(timeout=15) == 0, f"Application exit code: {process.returncode}")
    print("SSE HTTP smoke passed: 4 streams, 503 cap, query, cancellation, data version and clean exit")


def check_symbol_paging_http(opener, origin, get_json):
    require(isinstance(get_json("/api/symbols/search?q=cli_route_probe"), list),
            "The symbol search route must return a list rather than resolve search as an ID")
    path = "/api/symbols"
    query = path + "?format=page&q=SmokeNoMatchingSymbol&include_facets=1"
    require(get_json(path + "?q=SmokeNoMatchingSymbol") == [],
            "Legacy symbol queries must still return an array")
    page = get_json(query)
    require(isinstance(page, dict) and page.get("items") == [] and page.get("total") == 0
            and page.get("offset") == 0 and page.get("located_index", False) is None
            and page.get("facets") == {"workspace_total": 0, "type_counts": [], "workspace_type_counts": []}
            and isinstance(page.get("instance_id"), str) and bool(page["instance_id"])
            and type(page.get("data_revision")) is int,
            "Invalid empty symbol page: " + str(page))
    ids = get_json(query + "&fields=ids&offset=500")
    require(ids.get("ids") == [] and "items" not in ids and ids.get("offset") == 500,
            "Invalid ID-only symbol page: " + str(ids))
    verified = request_json(opener, origin, path + "/verify-selection", {
        "query": {"q": "SmokeNoMatchingSymbol"},
        "ids": ["missing-id"],
        "anchor_id": "missing-id",
    })
    require(verified.get("matched_ids") == [] and verified.get("anchor_index", False) is None
            and verified.get("instance_id") == page["instance_id"]
            and verified.get("data_revision") == page["data_revision"],
            "Invalid symbol selection verification: " + str(verified))
    for bad in ("format=invalid", "format=page&limit=501", "format=page&limit=10x",
                "format=page&offset=-1", "format=page&offset=999999999999999999999999",
                "format=page&issue_only=perhaps", "format=page&fields=other"):
        try:
            with opener.open(origin + path + "?" + bad, timeout=3):
                raise RuntimeError("Invalid pagination accepted: " + bad)
        except urllib.error.HTTPError as error:
            require(error.code == 400, f"Expected HTTP 400 for {bad}, got {error.code}")
            error.close()
    return page["instance_id"]


def benchmark_symbol_pages(opener, origin, bundle, stdout_path, log_dir):
    """Measure the old and new endpoints on the same disposable database."""
    fixture = bundle / "query-benchmark"
    fixture.mkdir()
    footprint_count = 500
    files = [(fixture / f"P{i}.kicad_mod", fixture / f"M{i}.step") for i in range(footprint_count)]
    for i, (footprint, model) in enumerate(files):
        if i % 10:
            footprint.write_text(f"(footprint P{i})", encoding="utf-8")
        if i % 16:
            model.write_text("ISO-10303-21;", encoding="utf-8")
    with closing(sqlite3.connect(bundle / "data/meta.db")) as db, db:
        db.execute("PRAGMA foreign_keys = ON")
        db.executemany("INSERT INTO component_libraries(id, name) VALUES (?, ?)",
                       [(f"bench-pkg-{i}", f"Package {i}") for i in range(2)])
        db.executemany("INSERT INTO libraries(id, name, file_path, component_library_id) VALUES (?, ?, '', ?)",
                       [(f"bench-lib-{i}", f"Library {i}", f"bench-pkg-{i % 2}") for i in range(10)])
        db.executemany("INSERT INTO footprints(id, name, library_path, footprint_lib_name) VALUES (?, ?, ?, 'Bench')",
                       [(f"bench-fp-{i}", f"P{i}", str(fp)) for i, (fp, _) in enumerate(files)])
        db.executemany("INSERT INTO models_3d(id, file_path) VALUES (?, ?)",
                       [(f"bench-model-{i}", str(model)) for i, (_, model) in enumerate(files)])
        db.executemany("INSERT INTO footprint_model_links(id, footprint_id, model_id) VALUES (?, ?, ?)",
                       [(f"bench-model-link-{i}", f"bench-fp-{i}", f"bench-model-{i}") for i in range(footprint_count)])
        db.executemany(
            "INSERT INTO symbols(id, library_id, name, lib_id, description, footprint_ref, component_type) "
            "VALUES (?, ?, ?, ?, ?, ?, ?)",
            [(f"bench-sym-{i:05d}", f"bench-lib-{i % 10}", f"PageBench-{i // 10:05d}",
              f"bench-lib-{i % 10}", "Generated for the query benchmark", f"Bench:P{i % footprint_count}",
              ("Resistor", "Capacitor", "legacy:unknown")[i % 3])
             for i in range(20000)])
        db.executemany("INSERT INTO symbol_footprint_links(id, symbol_id, footprint_id) VALUES (?, ?, ?)",
                       [(f"bench-link-{i}", f"bench-sym-{i:05d}", f"bench-fp-{i % footprint_count}")
                        for i in range(20000)])
        where = " WHERE 1=1 AND (s.name LIKE :keyword OR s.description LIKE :keyword OR s.mpn LIKE :keyword)"
        parameters = {"keyword": "%PageBench%", "limit": 100, "offset": 0,
                      "name": "PageBench-00075", "id": "bench-sym-00750"}
        queries = {
            "page": "SELECT s.id, c.locked FROM symbols s LEFT JOIN libraries l ON l.id = s.library_id "
                    "LEFT JOIN component_libraries c ON c.id = l.component_library_id" + where
                    + " ORDER BY s.name, s.id LIMIT :limit OFFSET :offset",
            "count": "SELECT COUNT(*) FROM symbols s" + where,
            "type_counts": "SELECT COALESCE(s.component_type, ''), COUNT(*) FROM symbols s" + where
                           + " GROUP BY 1 ORDER BY 2 DESC, 1",
            "locate": "SELECT COUNT(*) FROM symbols s" + where + " AND (s.name, s.id) < (:name, :id)",
        }
        query_plans = {name: [row[3] for row in db.execute("EXPLAIN QUERY PLAN " + sql, parameters)]
                       for name, sql in queries.items()}

    def stats(samples):
        return {"p50": round(statistics.median(samples), 3),
                "p95": round(sorted(samples)[math.ceil(len(samples) * .95) - 1], 3)}

    def request(path, expected):
        start = time.perf_counter()
        with opener.open(origin + path, timeout=30) as response:
            body = response.read()
        elapsed = (time.perf_counter() - start) * 1000
        decoded = json.loads(body)
        total = len(decoded) if isinstance(decoded, list) else decoded["total"]
        require(total == expected, f"Wrong total for {path}: {total}, expected {expected}")
        return elapsed, len(body)

    base = "/api/symbols?q=PageBench"
    paged = base + "&format=page&limit=100"
    cold_ms, _ = request(paged, 20000)
    variants = {
        "legacy": (base, 20000, r"symbols list: rows=20000 .*session_us=(\d+) stat_calls=(\d+)"),
        "page": (paged, 20000, r"symbols page: issue=false facets=false session_us=(\d+) .*stat_calls=(\d+)"),
        "facets": (paged + "&include_facets=1", 20000,
                   r"symbols page: issue=false facets=true session_us=(\d+) .*stat_calls=(\d+)"),
        "issues": (paged + "&issue_only=1",
                   sum(1 for i in range(20000) if i % footprint_count % 10 == 0
                       or i % footprint_count % 16 == 0),
                   r"symbols page: issue=true facets=false session_us=(\d+) .*stat_calls=(\d+)"),
    }
    measurements = {}
    for name, (path, expected_total, pattern) in variants.items():
        samples = [request(path, expected_total) for _ in range(20)]
        deadline = time.monotonic() + 2
        while True:
            entries = re.findall(pattern, stdout_path.read_text(encoding="utf-8", errors="replace"))[-20:]
            if len(entries) == 20 or time.monotonic() >= deadline:
                break
            time.sleep(.02)
        require(len(entries) == 20, f"Missing request metrics for {name}")
        measurements[name] = {
            "http_ms": stats([elapsed for elapsed, _ in samples]),
            "session_ms": stats([int(hold) / 1000 for hold, _ in entries]),
            "response_bytes": samples[-1][1],
            "stat_calls": max(int(stat_calls) for _, stat_calls in entries),
        }
    report = {"symbols": 20000, "footprints": footprint_count, "samples_per_query": 20,
              "cold_page_http_ms": round(cold_ms, 3), "measurements": measurements, "query_plans": query_plans}
    output = log_dir / "symbol-page-benchmark.json"
    output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2), flush=True)
    old, page, facets, issues = (measurements[name] for name in variants)
    require(page["response_bytes"] < old["response_bytes"] * .02 and page["stat_calls"] <= 200
            and page["session_ms"]["p95"] <= 50 and page["session_ms"]["p95"] < old["session_ms"]["p95"]
            and page["http_ms"]["p95"] <= 150, f"Ordinary page gate failed: {page}")
    require(facets["session_ms"]["p95"] <= 100 and facets["http_ms"]["p95"] <= 250,
            f"Facet page gate failed: {facets}")
    require(issues["session_ms"]["p95"] <= 100 and issues["http_ms"]["p95"] <= 1000,
            f"Issue page gate failed: {issues}")


def matching_config_payload(response):
    keys = ("schema_version", "revision", "rules", "exceptions")
    require(isinstance(response, dict) and all(key in response for key in keys),
            "Matching configuration is missing a required schema field")
    return {key: response[key] for key in keys}


def check_symbol_sublibraries_http(request, bundle, get_json):
    """Enumerate empty physical symbol files in disposable package roots only."""
    fixtures = bundle / "smoke library fixtures"
    symbols = fixtures / "symbols"
    files = (symbols / "Device.kicad_sym", symbols / "nested/Device.kicad_sym")
    empty_library = b'(kicad_symbol_lib (version 20231120) (generator smoke))\n'
    for path in files:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(empty_library)
    # A directory whose suffix looks like a symbol file must never be offered.
    (symbols / "not-a-file.kicad_sym").mkdir()

    def add_package(name, symbol_path):
        added = request("/api/component-libraries", {
            "action": "add", "name": name, "symbol_path": str(symbol_path),
            "footprint_path": str(fixtures / (name + " footprints")),
        })
        require(added.get("ok") is True, "Could not register smoke package: " + str(added))
        package_id = added.get("library", {}).get("id")
        require(isinstance(package_id, str) and bool(package_id), "Smoke package has no UUID")
        return package_id

    def catalog(package_id):
        result = request(f"/api/component-libraries/{package_id}/symbol-libraries")
        require(result.get("ok") is True and isinstance(result.get("libraries"), list)
                and type(result.get("can_create")) is bool
                and type(result.get("case_sensitive")) is bool,
                "Invalid symbol sublibrary response: " + str(result))
        return result

    directory_id = add_package("SmokeDirectory", symbols)
    directory = catalog(directory_id)
    require(directory["can_create"] is True, "Directory roots must permit new child libraries")
    require({row.get("path") for row in directory["libraries"]}
            == {"Device.kicad_sym", "nested/Device.kicad_sym"},
            "Empty or nested physical symbol libraries were hidden: " + str(directory))
    require(all(row.get("name") == "Device" and row.get("id") == ""
                for row in directory["libraries"]),
            "Unregistered child libraries must remain selectable without invented UUIDs")
    require(all(path.read_bytes() == empty_library for path in files),
            "Listing symbol libraries changed their contents")

    missing = fixtures / "not created symbols"
    missing_catalog = catalog(add_package("SmokeMissingDirectory", missing))
    require(missing_catalog["libraries"] == [] and missing_catalog["can_create"] is True
            and not missing.exists(), "Listing a missing root must not create it")

    direct = fixtures / "Direct.kicad_sym"
    direct.write_bytes(empty_library)
    direct_catalog = catalog(add_package("SmokeDirectFile", direct))
    require(direct_catalog["can_create"] is False
            and [row.get("path") for row in direct_catalog["libraries"]] == ["Direct.kicad_sym"],
            "A single-file root must expose only that symbol library: " + str(direct_catalog))

    invalid = request("/api/component-libraries", {
        "action": "add", "name": "SmokeInvalidFootprintRoot",
        "symbol_path": str(symbols), "footprint_path": str(direct),
    })
    require(invalid.get("ok") is False
            and invalid.get("error_code") == "invalid_library_path"
            and invalid.get("field") == "footprint_path"
            and ".kicad_sym" in invalid.get("error", ""),
            "A symbol file in the footprint path was accepted or not explained: " + str(invalid))
    before = next(row for row in get_json("/api/component-libraries") if row["id"] == directory_id)
    invalid_update = request("/api/component-libraries", {
        "action": "update", "id": directory_id, "name": "ShouldNotBeSaved",
        "symbol_path": str(symbols), "footprint_path": str(direct),
    })
    require(invalid_update.get("ok") is False and invalid_update.get("field") == "footprint_path",
            "Editing a library accepted a symbol file as its footprint directory")
    after = next(row for row in get_json("/api/component-libraries") if row["id"] == directory_id)
    require(after == before, "Rejected path edit changed the library registration")
    model_file = fixtures / "not-a-model-directory.STEP"
    model_file.write_text("ISO-10303-21;\nEND-ISO-10303-21;\n", encoding="utf-8")
    invalid_model = request("/api/component-libraries", {
        "action": "update", "id": directory_id, "name": "ShouldNotBeSaved",
        "symbol_path": str(symbols), "footprint_path": str(fixtures / "SmokeDirectory footprints"),
        "model_3d_path": str(model_file),
    })
    require(invalid_model.get("ok") is False
            and invalid_model.get("error_code") == "invalid_library_path"
            and invalid_model.get("field") == "model_3d_path",
            "A model file was accepted as a model directory: " + str(invalid_model))
    require(next(row for row in get_json("/api/component-libraries") if row["id"] == directory_id) == before,
            "Rejected model path edit changed the library registration")


def check_matching_http(request, bundle):
    """Exercise the actual matching routes; mutate only the relocated data copy."""
    base = "/api/component-type-matching"

    def healthy(response, revision=None):
        require(response.get("ok") is True and response.get("has_snapshot") is True
                and response.get("load_error") == "" and response.get("scope") == "global",
                "Matching configuration is unhealthy: " + str(response))
        if revision is not None:
            require(response.get("revision") == revision, "Unexpected matching configuration revision")

    def rejected(response, label):
        require(response.get("ok") is False and bool(response.get("error")), label + ": " + str(response))

    config_path = bundle / "data/config/component_type_matching.json"
    seed_path = bundle / "config/component_type_matching.json"
    seed_bytes = seed_path.read_bytes()
    initial = request(base)
    healthy(initial)
    require(not config_path.exists(), "Startup materialized the read-only seed in user data")
    healthy(request(base + "/reload", {}), initial.get("revision"))
    require(not config_path.exists(), "Reload materialized the read-only seed in user data")
    config = matching_config_payload(initial)
    revision = config["revision"]
    require(type(revision) is int and revision >= 0, "Invalid initial matching revision")
    sample = request(base + "/preview", {"sample": {"reference": "R?"}})
    require(sample.get("ok") is True and sample.get("mode") == "sample"
            and sample.get("source") == "saved" and sample.get("saved_healthy") is True
            and sample.get("revision") == revision and sample.get("status") == "matched"
            and sample.get("type_id") == "Resistor",
            "Saved R? sample did not match the resistor seed: " + str(sample))

    saved = request(base, {"config": config, "expected_revision": revision})
    require(saved.get("ok") is True and type(saved.get("revision")) is int
            and saved["revision"] == revision + 1, "Matching save failed: " + str(saved))
    current_revision = saved["revision"]
    current = request(base)
    healthy(current, current_revision)
    current_config = matching_config_payload(current)
    require(current_config == {**config, "revision": current_revision},
            "Saving changed matching rules or exceptions")
    rejected(request(base + "/apply", {"expected_revision": revision}), "Stale apply was accepted")
    applied = request(base + "/apply", {"expected_revision": current_revision})
    summary = applied.get("summary", {})
    require(applied.get("ok") is True and applied.get("source") == "saved"
            and summary.get("revision") == current_revision and summary.get("total") == 0
            and summary.get("type_updated") == 0 and applied.get("details") == [],
            "Empty database apply failed or imported local data: " + str(applied))
    rejected(request(base + "/preview", {"sample": {"reference": None}}),
             "Null sample reference was accepted")
    healthy(request(base + "/reload", {}), current_revision)

    # This path is rooted in the TemporaryDirectory bundle. The source project
    # seeds and the user's installed/portable configuration are never edited.
    require(config_path.is_file(), "Matching save did not create the portable configuration")
    valid_bytes = config_path.read_bytes()
    invalid_bytes = b'{"schema_version": 1, "rules": [ invalid smoke configuration\n'
    try:
        config_path.write_bytes(invalid_bytes)
        rejected(request(base + "/reload", {}), "Reload accepted a corrupt configuration")
        invalid = request(base)
        require(invalid.get("ok") is False and invalid.get("has_snapshot") is True
                and bool(invalid.get("load_error")) and invalid.get("scope") == "global"
                and matching_config_payload(invalid) == current_config,
                "Corrupt reload did not retain the last valid snapshot: " + str(invalid))
        rejected(request(base, {"config": current_config, "expected_revision": current_revision}),
                 "Save bypassed the configuration load error")
        require(config_path.read_bytes() == invalid_bytes, "Blocked save changed corrupt configuration bytes")
        rejected(request(base + "/apply", {"expected_revision": current_revision}),
                 "Apply bypassed the configuration load error")
        require(config_path.read_bytes() == invalid_bytes, "Blocked apply changed corrupt configuration bytes")
    finally:
        # Restore even when a regression assertion/HTTP operation above fails.
        config_path.write_bytes(valid_bytes)
        recovered = request(base + "/reload", {})
    healthy(recovered, current_revision)
    require(matching_config_payload(recovered) == current_config,
            "Reload did not recover the saved configuration")
    require(config_path.read_bytes() == valid_bytes, "Recovery changed the restored configuration bytes")
    require(seed_path.read_bytes() == seed_bytes, "Matching save or reload modified the distributed seed")
    health = request("/api/status")
    require(applied.get("instance_id") == health.get("instance_id")
            and type(applied.get("data_revision")) is int
            and applied["data_revision"] <= health.get("data_revision", -1),
            "Classification receipt cannot be reconciled against host status")
    for scope in ({}, {"component_library_id": "default"}):
        classified = request("/api/classify", scope)
        require(classified.get("ok") is True and classified.get("total") == 0,
                "Registered empty classification scope failed: " + str(classified))
    rejected(request("/api/classify", {"library_id": "unknown"}), "Unknown classification scope was accepted")
    rejected(request(base + "/preview", {"sample": {}, "component_library_id": "default"}),
             "Database selection was accepted for sample preview")
    require(not (bundle / "config/package_types.json").exists(), "Old package type dictionary was distributed")
    scanned = request("/api/duplicate-symbols/scan", {"component_library_id": "default"})
    require(scanned.get("ok") is True and scanned.get("symbols") == 0
            and not scanned.get("groups") and scanned.get("instance_id") == health.get("instance_id"),
            "Empty registered duplicate scan failed: " + str(scanned))
    readback = request("/api/duplicate-symbols?scan_id=" + str(scanned["scan_id"]))
    require(readback == scanned, "Duplicate scan page did not preserve the captured snapshot")


def wait_for_application(process, log_path, opener, data_dir, previous_log_sizes=None):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        require(process.poll() is None, f"Application exited early: {process.returncode}")
        logs = log_path.read_text(encoding="utf-8", errors="replace")
        for log in data_dir.glob("*.log"):
            offset = (previous_log_sizes or {}).get(log, 0)
            logs += log.read_bytes()[offset:].decode("utf-8", errors="replace")
        match = re.search(r"Server bound to (127\.0\.0\.1:\d+)", logs)
        if match:
            url = "http://" + match.group(1)
            try:
                with opener.open(url + "/api/status", timeout=1) as response:
                    if json.load(response).get("ok") is True:
                        return url
            except (OSError, urllib.error.URLError):
                pass
        time.sleep(.1)
    raise RuntimeError("Application did not become ready within 30 seconds")


def check_instance_restart(binary, env, opener, log_dir, previous_instance_id):
    log_path = log_dir / "restart-stdout.log"
    data_dir = binary.parent / "data"
    with closing(sqlite3.connect(data_dir / "meta.db")) as db:
        persisted = db.execute("SELECT revision FROM kforge_data_revision WHERE id = 1").fetchone()
    require(persisted is not None and type(persisted[0]) is int and persisted[0] > 0,
            "Restart fixture has no committed persisted kforge_data_revision row: " + str(persisted))
    persisted_revision = persisted[0]
    previous_log_sizes = {log: log.stat().st_size for log in data_dir.glob("*.log")}
    with log_path.open("w", encoding="utf-8") as stdout:
        process = subprocess.Popen([str(binary), "--headless", "--no-auto-import"],
                                   cwd=binary.parent, env=env, stdout=stdout, stderr=subprocess.STDOUT)
        try:
            url = wait_for_application(process, log_path, opener, data_dir, previous_log_sizes)
            page = request_json(opener, url, "/api/symbols?format=page&fields=ids")
            require(page.get("instance_id") and page["instance_id"] != previous_instance_id
                    and page.get("data_revision") == persisted_revision,
                    "Restart must refresh instance_id while preserving the persisted data revision: "
                    + str(page) + " (persisted " + str(persisted_revision) + ")")
            require(request_json(opener, url, "/api/bye", {}).get("ok") is True, "Restart shutdown failed")
            require(process.wait(timeout=15) == 0, f"Application exit code: {process.returncode}")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)


def check_headless_timeout_exit(binary, env, opener, log_dir):
    data_dir = binary.parent / "data"

    # Case 1: Active SSE stream keeps host alive beyond --heartbeat-timeout-ms without /api/status.
    sse_log_path = log_dir / "timeout-sse-stdout.log"
    previous_log_sizes = {log: log.stat().st_size for log in data_dir.glob("*.log")}
    with sse_log_path.open("w", encoding="utf-8") as stdout:
        process = subprocess.Popen(
            [str(binary), "--headless", "--no-auto-import", "--heartbeat-timeout-ms", "2500"],
            cwd=binary.parent, env=env, stdout=stdout, stderr=subprocess.STDOUT,
        )
        try:
            url = wait_for_application(process, sse_log_path, opener, data_dir, previous_log_sizes)
            stream = opener.open(url + "/api/events", timeout=15)
            try:
                require(stream.headers.get_content_type() == "text/event-stream", "Invalid SSE content type")
                require(stream.readline() == b"retry: 1500\n" and stream.readline() == b": connected\n"
                        and stream.readline() == b"\n", "Invalid SSE handshake")
                time.sleep(3.2)
                page = request_json(opener, url, "/api/symbols?format=page&limit=1")
                require(isinstance(page.get("items"), list) and "data_revision" in page,
                        "Server did not stay alive via SSE stream past timeout: " + str(page))
            finally:
                stream.close()
            require(process.wait(timeout=15) == 0,
                    f"Headless server did not exit cleanly after closing SSE (code={process.returncode})")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)

    # Case 2: With zero SSE streams and no /api/status heartbeat, host exits cleanly after timeout.
    idle_log_path = log_dir / "timeout-idle-stdout.log"
    previous_log_sizes = {log: log.stat().st_size for log in data_dir.glob("*.log")}
    with idle_log_path.open("w", encoding="utf-8") as stdout:
        process = subprocess.Popen(
            [str(binary), "--headless", "--no-auto-import", "--heartbeat-timeout-ms", "2000"],
            cwd=binary.parent, env=env, stdout=stdout, stderr=subprocess.STDOUT,
        )
        try:
            wait_for_application(process, idle_log_path, opener, data_dir, previous_log_sizes)
            require(process.wait(timeout=15) == 0,
                    f"Idle headless server did not exit on heartbeat timeout (code={process.returncode})")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
    print("Headless SSE/heartbeat timeout exit smoke passed")


def check_dev_mount(binary, env, opener, log_dir):
    bundle = binary.parent
    plugin = bundle.parent / "external plugin"
    dist = plugin / "dist"
    dist.mkdir(parents=True)
    manifest = {"manifestVersion": 2, "id": "smoke.external", "name": "External smoke",
                "version": "1.0.0", "icon": "icon.svg",
                "frontend": {"root": "dist", "entry": "index.js"}}
    (plugin / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
    (plugin / "icon.svg").write_text("<svg/>", encoding="utf-8")
    entry = dist / "index.js"
    entry.write_text("export default 1", encoding="utf-8")
    previous = {file: file.stat().st_size for file in (bundle / "data").glob("*.log")}
    log = log_dir / "dev-mount.log"
    with log.open("w", encoding="utf-8") as output:
        process = subprocess.Popen([str(binary), "--headless", "--no-auto-import",
                                    "--dev-plugin-dir=" + str(plugin)], cwd=bundle,
                                   env=env, stdout=output, stderr=subprocess.STDOUT)
        try:
            origin = wait_for_application(process, log, opener, bundle / "data", previous)
            with opener.open(origin + "/api/plugins", timeout=5) as res:
                descriptor = next(item for item in json.load(res) if item["id"] == manifest["id"])
            with opener.open(origin + descriptor["icon_url"], timeout=5) as res:
                require(res.read() == b"<svg/>", "Unexpected external icon")
            for version in (1, 2):
                code = f"export default {version}"
                entry.write_text(code, encoding="utf-8")
                with opener.open(origin + descriptor["frontend"]["entry_url"], timeout=5) as res:
                    require(res.read().decode() == code, "Stale external asset")
            require(all(json.loads(file.read_text(encoding="utf-8"))["id"] != manifest["id"]
                        for file in (bundle / "plugins").glob("*/manifest.json")), "Dev plugin copied")
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=10)


def smoke_test(binary, log_dir, symbol_page_benchmark=False):
    binary = binary.resolve(strict=True)
    log_dir.mkdir(parents=True, exist_ok=True)
    log_dir = log_dir.resolve()
    with tempfile.TemporaryDirectory(prefix="KiCad Forge smoke ") as temp:
        # macOS /var is a system alias for /private/var. Use the physical
        # fixture root so the app's intentional no-redirection checks exercise
        # the package paths rather than rejecting the test runner's temp alias.
        bundle = Path(temp).resolve(strict=True) / "relocated application"
        shutil.copytree(binary.parent, bundle)
        application = bundle / binary.name
        for name in REQUIRED_LICENSES:
            require((bundle / "licenses" / name).is_file(), "Missing bundled dependency license: " + name)
        env = os.environ.copy()
        if os.name == "nt":
            # A missing bundled DLL must not be hidden by the build toolchain's PATH.
            system_root = env["SYSTEMROOT"]
            env["PATH"] = os.pathsep.join((system_root, str(Path(system_root) / "System32"),
                                         str(Path(sys.executable).parent)))
        stdout_path = log_dir / "smoke-stdout.log"
        with stdout_path.open("w", encoding="utf-8") as stdout:
            process = subprocess.Popen([str(application), "--headless", "--no-auto-import"], cwd=bundle,
                                       env=env, stdout=stdout, stderr=subprocess.STDOUT)
            try:
                opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                url = wait_for_application(process, stdout_path, opener, bundle / "data")

                def get_json(path):
                    with opener.open(url + path, timeout=3) as response:
                        return json.load(response)

                require(get_json("/api/status")["ok"] is True, "Health check failed")
                import_status = get_json("/api/import-status")
                require(import_status.get("importing") is False, "Disabled auto-import unexpectedly started")
                require(import_status.get("progress") == {"phase": "idle", "completed": 0, "total": 0},
                        "Import task snapshot is missing or invalid: " + str(import_status))
                require(not {"symbols", "footprints", "models", "busy", "counts_available", "counts_stale"}
                        .intersection(import_status), "Import progress still exposes database statistics")
                require(isinstance(get_json("/api/libraries"), list), "Library query failed")
                instance_id = check_symbol_paging_http(opener, url, get_json)
                empty_name = "Smoke_EmptySymbols"
                empty_created = request_json(opener, url, "/api/libraries",
                                             {"action": "create", "name": empty_name})
                require(empty_created.get("ok") is True, "Could not register an empty symbol library")
                empty_libraries = [library for library in get_json("/api/libraries")
                                   if library.get("name") == empty_name]
                require(len(empty_libraries) == 1 and empty_libraries[0].get("symbol_count") == 0,
                        "An empty symbol library was hidden from /api/libraries")
                check_symbol_sublibraries_http(
                    lambda path, payload=None: request_json(opener, url, path, payload), bundle, get_json)
                check_matching_http(lambda path, payload=None: request_json(opener, url, path, payload), bundle)
                plugins = get_json("/api/plugins")
                require(isinstance(plugins, list), "Plugin query failed")
                manifests = [json.loads(p.read_text(encoding="utf-8"))
                             for p in (bundle / "plugins").glob("*/manifest.json")]
                expected_plugins = {manifest["id"] for manifest in manifests}
                require(expected_plugins, "No bundled plugin manifests found")
                require(expected_plugins <= {p["id"] for p in plugins}, "Bundled plugins were not discovered")
                for manifest in manifests:
                    # Frontend-only v2 plugins have no Python entry point.
                    if manifest.get("manifestVersion", 1) >= 2 and not manifest.get("python"):
                        continue
                    plugin_id = manifest["id"]
                    # Declared actions only: the task API must not open undeclared
                    # Python entry points.
                    strict_request = urllib.request.Request(
                        url + "/api/tasks", method="POST",
                        data=json.dumps({"plugin_id": plugin_id, "action": "ci_undeclared_action",
                                         "args": {}}).encode("utf-8"),
                        headers={"Content-Type": "application/json"})
                    try:
                        with opener.open(strict_request, timeout=5) as response:
                            raise RuntimeError("Undeclared task action was accepted: " + response.read().decode())
                    except urllib.error.HTTPError as error:
                        problem = json.load(error)
                        require(problem.get("error_code") == "action_unknown",
                                "Wrong undeclared-action error: " + str(problem))
                with opener.open(url + "/", timeout=3) as response:
                    require("text/html" in response.headers.get("Content-Type", ""), "Frontend is not HTML")
                    html = response.read().decode("utf-8")
                assets = re.findall(r'(?:src|href)="(/assets/[^"?#]+)', html)
                require(assets, "No built frontend assets found")
                for asset in assets:
                    with opener.open(url + asset, timeout=3) as response:
                        require(bool(response.read()), "Empty frontend asset: " + asset)
                if symbol_page_benchmark:
                    benchmark_symbol_pages(opener, url, bundle, stdout_path, log_dir)

                check_event_streams_and_shutdown(opener, url, process)
                check_instance_restart(application, env, opener, log_dir, instance_id)
                check_headless_timeout_exit(application, env, opener, log_dir)
                check_dev_mount(application, env, opener, log_dir)
                database = bundle / "data/meta.db"
                require(database.is_file(), "Portable database was not created")
                with closing(sqlite3.connect(database)) as db:
                    require(db.execute("PRAGMA integrity_check").fetchone()[0] == "ok", "Database integrity check failed")
                    tables = {row[0] for row in db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
                    require({"symbols", "footprints", "libraries"} <= tables, "Database migrations were not applied")
                print("Smoke test passed: relocated bundle, matching HTTP routes and recovery, "
                      "frontend assets, plugins, database, clean exit")
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=10)
                for log in (bundle / "data").glob("*.log"):
                    shutil.copy2(log, log_dir / log.name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--log-dir", type=Path, default=Path("test-results"))
    parser.add_argument("--symbol-page-benchmark", action="store_true")
    args = parser.parse_args()
    try:
        smoke_failed_startup(args.binary, args.log_dir)
        smoke_test(args.binary, args.log_dir, args.symbol_page_benchmark)
    except Exception:
        for log in args.log_dir.glob("*.log"):
            print(f"--- {log.name} ---", flush=True)
            print(log.read_text(encoding="utf-8", errors="replace")[-12000:], flush=True)
        raise


if __name__ == "__main__":
    main()
