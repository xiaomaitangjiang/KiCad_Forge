"""Mount a generated DMG and exercise an isolated installed app with private Python."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import struct
import sys
import tempfile
import time
import urllib.request

if __package__:
    from .app_version import read_version
    from .build_dmg import LAYOUT_SCRIPT
    from .stage_distribution import cli_executable
    from .sign_macos_bundle import verify_bundle, assessment
else:
    from app_version import read_version
    from build_dmg import LAYOUT_SCRIPT
    from stage_distribution import cli_executable
    from sign_macos_bundle import verify_bundle, assessment


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def inventory(app):
    return {p.relative_to(app).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in app.rglob("*") if p.is_file()}


def check_dmg_layout(mount):
    require((mount / "KiCad Forge.app/Contents/Info.plist").is_file(), "DMG application bundle is missing")
    applications = mount / "Applications"
    require(applications.is_symlink() and os.readlink(applications) == "/Applications",
            "DMG is missing its drag-to-Applications link")
    require((mount / ".background/background.png").is_file(), "DMG background is missing")
    require((mount / ".DS_Store").is_file(), "DMG Finder layout is missing")
    check_saved_background(mount / ".DS_Store")
    subprocess.run(["/usr/bin/osascript", str(LAYOUT_SCRIPT), str(mount), "verify"], check=True, timeout=60)


def check_saved_background(path):
    """Read only Finder's root icon-view plist, not a general DS_Store parser.

    macOS 15 renders the saved background but its AppleScript getter raises
    -10000. The icon-view record is a length-prefixed binary plist, readable
    with plistlib. Check its picture mode and volume-relative Alias path.
    """
    require(path.stat().st_size <= 4 * 1024 * 1024, "DMG Finder metadata is unexpectedly large")
    data = path.read_bytes()
    marker = struct.pack(">I", 1) + ".".encode("utf-16be") + b"icvpblob"
    require(data.startswith(b"\0\0\0\1Bud1") and data.count(marker) == 1,
            "DMG root icon-view metadata is missing or ambiguous")
    offset = data.index(marker) + len(marker)
    size = int.from_bytes(data[offset:offset + 4], "big")
    require(0 < size <= len(data) - offset - 4, "DMG icon-view plist is truncated")
    options = plistlib.loads(data[offset + 4:offset + 4 + size])
    require(isinstance(options, dict) and options.get("backgroundType") == 2,
            "DMG picture background was not saved")
    alias = options.get("backgroundImageAlias")
    relative = b"/.background/background.png"
    # Alias record tag 18 contains the POSIX path relative to its volume.
    expected = struct.pack(">HH", 18, len(relative)) + relative
    require(isinstance(alias, bytes) and expected in alias,
            "DMG saved background does not point to its bundled picture")


def check_app(app, home, log_dir, platform="macosx"):
    if platform == "macosx":
        binary = app / "Contents/MacOS/KiCad_Forge"
        resources = app / "Contents/Resources"
        python = app / "Contents/Resources/python/bin/python3"
        verify_bundle(app)
        log_dir.mkdir(parents=True, exist_ok=True)
        (log_dir / "macos-gatekeeper.json").write_text(json.dumps(assessment(app), indent=2), encoding="utf-8")
        data = home / "Library/Application Support/KiCad_Forge/data"
    else:
        binary = app / ("KiCad_Forge.exe" if platform == "mingw" else "KiCad_Forge")
        resources = app
        python = app / "runtime/python" / ("python.exe" if platform == "mingw" else "bin/python3")
        data = home / ("AppData/Roaming/KiCad_Forge/data" if platform == "mingw" else ".KiCad_Forge")
    empty_path = home / "empty-path"
    empty_path.mkdir()
    env = dict(os.environ, HOME=str(home), APPDATA=str(home / "AppData/Roaming"), PATH=str(empty_path),
               PYTHONHOME=str(home / "invalid-python-home"), PYTHONPATH=str(home / "outside-python-packages"),
               PYTHONUSERBASE=str(home / "outside-python-userbase"))
    require(shutil.which("python", path=env["PATH"]) is None and shutil.which("python3", path=env["PATH"]) is None,
            "Smoke environment still exposes external Python")
    cli = binary.with_name(cli_executable(platform))
    version = subprocess.run([str(cli), "--version"], check=True, capture_output=True, env=env, timeout=10)
    require(version.stdout.decode().strip() == "kiforge-cli " + read_version(), "Installed CLI version mismatch")
    result = subprocess.run([str(python), "-E", "-s", "-B", "-X", "utf8", "-c",
        "import sys,ssl,certifi; ssl.create_default_context(cafile=certifi.where()); print(sys.executable)"],
        check=True, capture_output=True, text=True, env=env, timeout=20)
    require(str(app) in result.stdout, "Python resolved outside the installed app")
    for plugin in (resources / "plugins").iterdir():
        if not (plugin / "manifest.json").is_file():
            continue
        result = subprocess.run([str(python), "-E", "-s", "-B", "-X", "utf8", str(plugin / "plugin.py"), "info", "{}"],
            check=True, capture_output=True, text=True, env=env, timeout=20)
        require(isinstance(json.loads(result.stdout), dict), "Bundled plugin did not return JSON")
    before = inventory(app)
    log_dir.mkdir(parents=True, exist_ok=True)
    log = log_dir / (platform + "-installed-app.log")
    with log.open("w", encoding="utf-8") as output:
        process = subprocess.Popen([str(binary), "--headless", "--no-auto-import"],
                                   cwd=home, env=env, stdout=output, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 30
            origin = None
            while time.monotonic() < deadline:
                require(process.poll() is None, "Installed app exited early; see " + str(log))
                logs = log.read_text(encoding="utf-8", errors="replace")
                if (data / "forge.log").exists():
                    logs += (data / "forge.log").read_text(encoding="utf-8", errors="replace")
                match = re.search(r"Server bound to (127\.0\.0\.1:\d+)", logs)
                if match:
                    origin = "http://" + match.group(1)
                    break
                time.sleep(0.1)
            require(origin, "Installed app did not start its HTTP service")
            opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

            def request(path, body=None):
                request = urllib.request.Request(origin + path,
                    data=None if body is None else json.dumps(body).encode(),
                    headers={"Content-Type": "application/json"})
                with opener.open(request, timeout=5) as response:
                    return json.load(response)

            require(request("/api/app-info").get("version") == read_version(), "Installed host version mismatch")
            require(isinstance(request("/api/status"), dict), "Installed status API failed")
            while time.monotonic() < deadline and not any((data / "run").glob("*.json")):
                time.sleep(0.1)
            status = subprocess.run([str(cli), "status"], check=True, capture_output=True, env=env, timeout=10)
            require(json.loads(status.stdout)["data"]["instance_id"] == request("/api/status")["instance_id"],
                    "Installed CLI discovered the wrong instance")
            matching = request("/api/component-type-matching")
            require(matching.get("ok") is True and matching.get("has_snapshot") is True
                    and matching.get("load_error") == "",
                    "Installed matching seed configuration failed: " + str(matching))
            types = request("/api/component-types")
            require(isinstance(types, list) and any(item.get("id") == "Resistor" for item in types),
                    "Installed component types seed failed: " + str(types))
            with opener.open(origin + "/", timeout=5) as response:
                require(b"<html" in response.read().lower(), "Installed frontend is missing")
            plugins = request("/api/plugins")
            require({"com.kicad_forge.lcsc_import", "com.kicad_forge.git_version"}
                    <= {p["id"] for p in plugins}, "Bundled plugins were not discovered")
            # info is intentionally not a public declared action. Use LCSC's
            # declared analyze action with invalid input: entirely offline,
            # but it must reach Python's business validation through the host.
            for plugin in [p for p in plugins if p["id"] == "com.kicad_forge.lcsc_import"]:
                task = request("/api/tasks", {"plugin_id": plugin["id"], "action": "analyze", "args": {"lcsc_id": "invalid"}})
                task_id = task.get("task_id") or task.get("id")
                require(task_id, "Plugin analyze task was not created: " + str(task))
                task_deadline = time.monotonic() + 20
                while time.monotonic() < task_deadline:
                    state = request("/api/tasks/" + task_id)
                    if state.get("state") in ("succeeded", "failed", "cancelled"):
                        break
                    time.sleep(0.1)
                require(state.get("state") == "failed" and "invalid LCSC part number" in json.dumps(state),
                        "Host did not reach bundled Python validation: " + str(state))
            require(request("/api/bye", {}).get("ok") is True, "Installed app shutdown failed")
            require(process.wait(timeout=15) == 0, "Installed app exited with an error")
            require((data / "meta.db").is_file(), "Database was not created in the isolated user data directory")
            require(inventory(app) == before, "Running the app modified its signed/immutable bundle")
            if platform == "macosx":
                verify_bundle(app)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=10)
    print(platform + " installed-app smoke passed: no external Python, user data, frontend, TLS certificates and both plugins")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dmg", required=True, type=Path)
    args = parser.parse_args()
    require(sys.platform == "darwin", "This test must run on a Mac")
    with tempfile.TemporaryDirectory(prefix="KiForge install smoke ") as temporary:
        root = Path(temporary)
        mount = root / "mounted"
        mount.mkdir()
        subprocess.run(["hdiutil", "attach", "-readonly", "-nobrowse", "-mountpoint", str(mount),
                        str(args.dmg.resolve(strict=True))], check=True, timeout=40)
        try:
            check_dmg_layout(mount)
            subprocess.run(["/usr/sbin/screencapture", "-x", "test-results/macos-dmg-layout.png"],
                           check=True, timeout=10)
            app = root / "Applications/KiCad Forge.app"
            shutil.copytree(mount / "KiCad Forge.app", app, symlinks=True)
        finally:
            subprocess.run(["hdiutil", "detach", str(mount)], check=True, timeout=40)
        home = root / "user home"
        home.mkdir()
        check_app(app, home, Path("test-results"))


if __name__ == "__main__":
    main()
