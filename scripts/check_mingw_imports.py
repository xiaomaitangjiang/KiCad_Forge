"""Check that MinGW executables use the locked static compression libraries."""

import argparse
from pathlib import Path
import subprocess


TARGETS = ("KiCad_Forge", "kiforge-cli", "test_stacktrace", "test_data_integrity")
UNEXPECTED = {"zlib1.dll", "libz-1.dll", "libzstd.dll"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    failures = []
    for target in TARGETS:
        binary = args.directory / (target + ".exe")
        result = subprocess.run(["objdump", "-p", str(binary)], check=True,
                                capture_output=True, text=True, errors="replace")
        imports = {line.split("DLL Name:", 1)[1].strip().lower()
                   for line in result.stdout.splitlines() if "DLL Name:" in line}
        if not imports:
            raise ValueError(f"No PE imports reported for {binary}")
        unexpected = sorted(imports & UNEXPECTED)
        if unexpected:
            failures.append(f"{target}: {', '.join(unexpected)}")
    if failures:
        raise SystemExit("\n".join(failures))
    print("MinGW imports OK for " + ", ".join(TARGETS))


if __name__ == "__main__":
    main()
