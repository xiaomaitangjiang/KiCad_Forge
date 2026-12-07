"""Stage a portable application bundle and create its ZIP archive."""

import argparse
from pathlib import Path
import shutil

if __package__:
    from .stage_distribution import REQUIRED_LICENSES, CONFIG_FILES, cli_executable
else:
    from stage_distribution import REQUIRED_LICENSES, CONFIG_FILES, cli_executable


def stage_bundle(binary, name, output):
    binary = binary.resolve(strict=True)
    cli = binary.with_name(cli_executable("mingw" if binary.suffix.lower() == ".exe" else "linux"))
    if not cli.is_file() or cli.is_symlink():
        raise FileNotFoundError("Build asset missing: " + str(cli))
    output = output.resolve()
    # The name comes from workflow inputs/local CLI use. Validate before the
    # existing bundle directory is removed, including on Windows.
    if not name or name in (".", "..") or any(c in name for c in ('/', '\\', ':')):
        raise ValueError("--name must be one directory name")
    bundle = output / name
    if bundle.is_symlink() or bundle.resolve().parent != output:
        raise ValueError("Bundle destination must be a direct directory inside --output")
    if binary == bundle or bundle in binary.parents:
        raise ValueError("The input binary cannot be inside the bundle destination")
    required = ("webui", "plugins", "licenses")
    for directory in required:
        if not (binary.parent / directory).is_dir():
            raise FileNotFoundError("Build output is incomplete: " + directory)
    for license_name in REQUIRED_LICENSES:
        if not (binary.parent / "licenses" / license_name).is_file():
            raise FileNotFoundError("Required dependency license missing: " + license_name)
    for config_name in CONFIG_FILES:
        if not (binary.parent / "config" / config_name).is_file():
            raise FileNotFoundError("Required distribution configuration missing: " + config_name)
    if bundle.exists():
        shutil.rmtree(bundle)
    bundle.mkdir(parents=True)
    shutil.copy2(binary, bundle / binary.name)
    shutil.copy2(cli, bundle / cli.name)
    for directory in required:
        shutil.copytree(binary.parent / directory, bundle / directory,
                        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", ".git", ".kiforge-cli-*", "fetched", "staging"))
    (bundle / "config").mkdir()
    for config_name in CONFIG_FILES:
        shutil.copy2(binary.parent / "config" / config_name, bundle / "config" / config_name)
    for dll in binary.parent.glob("*.dll"):
        shutil.copy2(dll, bundle / dll.name)
    (bundle / "data").mkdir()
    project = Path(__file__).resolve().parents[1]
    for filename in ("README.md", "LICENSE"):
        shutil.copy2(project / filename, bundle / filename)
    archive = shutil.make_archive(str(output / name), "zip", output, name)
    return archive


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--name", required=True)
    parser.add_argument("--output", type=Path, default=Path("dist"))
    args = parser.parse_args()
    archive = stage_bundle(args.binary, args.name, args.output)
    print(archive)


if __name__ == "__main__":
    main()
