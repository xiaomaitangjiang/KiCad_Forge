"""Read the common application and installer version."""

from pathlib import Path
import re


def validate_version(value):
    if not re.fullmatch(r"(?:0|[1-9][0-9]{0,4})(?:\.(?:0|[1-9][0-9]{0,4})){2}", value):
        raise ValueError("Expected a canonical major.minor.patch version")
    if any(int(part) > 65535 for part in value.split(".")):
        raise ValueError("Version component exceeds 65535")
    return value


def read_version(path=Path(__file__).resolve().parents[1] / "VERSION"):
    data = path.read_bytes()
    data = data[:-2] if data.endswith(b"\r\n") else data.removesuffix(b"\n")
    return validate_version(data.decode("ascii"))


if __name__ == "__main__":
    print(read_version())
