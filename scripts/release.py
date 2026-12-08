"""Native release driver used by the xmake release task."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

from app_version import read_version
from verify_distributions import verify_distributions

ROOT = Path(__file__).resolve().parents[1]
FORMATS = {"mingw": ("nsis", "zip"), "linux": ("deb", "targz", "zip"), "macosx": ("dmg", "zip")}


def main():
    host = {"win32": "mingw", "darwin": "macosx"}.get(sys.platform, "linux")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plat", default=host, choices=FORMATS)
    parser.add_argument("--arch", default={"amd64": "x86_64", "aarch64": "arm64"}.get(
        platform.machine().lower(), platform.machine().lower()))
    parser.add_argument("--portable-deps", choices=("y", "n"), default="y")
    parser.add_argument("--output", type=Path, default=ROOT / "dist/installers")
    parser.add_argument("--formats")
    parser.add_argument("--jobs", type=int, default=2)
    for name in ("no-pack", "skip-tests", "download-packaging-deps", "smoke", "keep-config"):
        parser.add_argument("--" + name, action="store_true")
    args = parser.parse_args()
    formats = args.formats.split(",") if args.formats is not None else FORMATS[host]
    if args.plat != host or args.jobs < 1 or not set(formats) <= set(FORMATS[host]):
        parser.error("Invalid native platform, jobs or formats")
    if args.smoke and (args.no_pack or (host == "mingw" and "zip" not in formats)
                       or (host == "macosx" and "dmg" not in formats)):
        parser.error("Smoke testing requires a compatible package format")
    if args.arch not in (("arm64", "x86_64") if host == "macosx" else ("x86_64",)):
        parser.error("Unsupported native distribution architecture")
    version = read_version()
    env = dict(os.environ, KFORGE_NO_COMPILE_COMMANDS="1", KFORGE_PACKAGE_VERSION=version)
    state = ROOT / "build/release-runs"
    state.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=state) as work:
        build_dir = ROOT / "build"
        if not args.keep_config:
            env["XMAKE_CONFIGDIR"] = work
            build_dir = (Path(tempfile.mkdtemp(prefix="binaries-", dir=state)) if args.no_pack
                         else Path(work) / "build")

        def run(*command):
            subprocess.run(list(map(str, command)), cwd=ROOT, env=env, check=True)

        def script(name, *arguments):
            run(sys.executable, "-B", ROOT / "scripts" / name, *arguments)

        if args.portable_deps == "y" or host != "mingw":
            script("prepare_dependencies.py", "--plat", host, "--arch", args.arch, "--mode", "release")
            env["PCRE2_SDK_DIR"] = str(ROOT / "build/dependencies/pcre2" / host / args.arch / "release/install")
        if not args.no_pack:
            download = ["--download"] if args.download_packaging_deps else []
            script("prepare_packaging.py", "--platform", host, "--arch", args.arch, *download)
        npm = shutil.which("npm.cmd" if host == "mingw" else "npm") or "npm"
        for project in ("webui", "webui/packages/plugin-cli", *sorted(ROOT.glob("examples/plugins/demo_*")),
                        "plugins/git_version/frontend", "plugins/lcsc_import/frontend"):
            run(npm, "ci", "--prefix", project, "--no-audit", "--no-fund")
        run("xmake", "f", "-y", "-p", host, "-a", args.arch, "-m", "release", "-o", build_dir,
            "--portable_deps=" + args.portable_deps)
        run("xmake", "build", "-y", "-j", args.jobs, *(["KiCad_Forge"] if args.skip_tests else []))
        target_dir = build_dir / host / args.arch / "release"
        metadata = json.loads((target_dir / "kforge-build-meta.json").read_text(encoding="utf-8"))
        if (metadata.get("plat"), metadata.get("arch"), metadata.get("mode"), metadata.get("version")) != (
            host, args.arch, "release", version
        ):
            raise ValueError("Unexpected build metadata")
        if not args.skip_tests:
            run("xmake", "test", "-v")
            if host == "mingw":
                script("check_mingw_imports.py", target_dir)
            suffix = ".exe" if host == "mingw" else ""
            script("smoke_crash.py", "--binary", target_dir / ("test_stacktrace" + suffix),
                   "--cli-fixture", target_dir / ("test_cli_diagnostics" + suffix))
        if args.no_pack:
            print("Release binaries:", target_dir)
            return
        # Verify this run in isolation before replacing an existing distribution.
        packages = Path(work) / "packages"
        run("xmake", "pack", "--autobuild=n", "-j", "1", "-o", packages, "-f", ",".join(formats))
        files = verify_distributions(packages, host, args.arch, version, formats)
        for file in files:
            if args.smoke:
                if file.suffix == ".dmg":
                    script("smoke_macos.py", "--dmg", file)
                elif host == "linux" or (host == "mingw" and file.suffix == ".zip"):
                    script("smoke_distribution.py", "--platform", host, "--archive", file)
        args.output.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.output) as staging:
            entries = []
            for file in files:
                staged = Path(staging) / file.name
                shutil.copyfile(file, staged)
                with staged.open("rb") as stream:
                    entries.append(hashlib.file_digest(stream, "sha256").hexdigest() + "  " + file.name)
            sums = Path(staging) / "SHA256SUMS.txt"
            sums.write_text("\n".join(entries) + "\n", encoding="ascii")
            for file in [*files, sums]:
                os.replace(Path(staging) / file.name, args.output / file.name)


if __name__ == "__main__":
    main()
