"""Require all native installer/archive outputs before CI uploads a Release build."""

import argparse
from pathlib import Path
import sys

if __package__:
    from .app_version import read_version, validate_version
    from .sync_runtime_assets import check_directory_chain, checked_stat
else:
    from app_version import read_version, validate_version
    from sync_runtime_assets import check_directory_chain, checked_stat


def verify_distributions(directory, platform, arch, version, formats=None):
    extensions = {("linux", "x86_64"): ("deb", "tar.gz", "zip"),
                  ("mingw", "x86_64"): ("exe", "zip"),
                  ("macosx", "arm64"): ("dmg", "zip"),
                  ("macosx", "x86_64"): ("dmg", "zip")}.get((platform, arch))
    validate_version(version)
    if not extensions:
        raise ValueError("Unsupported distribution platform/architecture/version")
    if formats is not None:
        selected = [{"nsis": "exe", "targz": "tar.gz"}.get(f, f) for f in formats]
        if not selected or not set(selected) <= set(extensions):
            raise ValueError("Unsupported distribution format")
        extensions = [ext for ext in extensions if ext in selected]
    directory = Path(directory).absolute()
    check_directory_chain(directory, required=True)
    paths = [directory / f"KiCad_Forge-{platform}-{arch}-{version}.{extension}" for extension in extensions]
    for path in paths:
        info = checked_stat(path)
        if not path.is_file() or info.st_size == 0:
            raise ValueError("Distribution is empty or is not a file: " + str(path))
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", required=True, type=Path)
    parser.add_argument("--platform", required=True)
    parser.add_argument("--arch", required=True)
    parser.add_argument("--version", default=read_version())
    parser.add_argument("--formats", help="Comma-separated XPack formats")
    args = parser.parse_args()
    try:
        for path in verify_distributions(args.directory, args.platform, args.arch, args.version,
                                         args.formats.split(",") if args.formats is not None else None):
            print(path.name + ": " + str(path.stat().st_size) + " bytes")
    except (OSError, ValueError) as error:
        print("Distribution verification failed: " + str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
