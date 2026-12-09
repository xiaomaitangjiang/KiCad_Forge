#!/usr/bin/env python3
"""Generate C++ API reference documentation with MrDocs.

The script is intentionally stdlib-only and fully independent from the xmake
build. It derives isolated compilation databases from the repository-root
``compile_commands.json`` and writes every intermediate file and generated
document below ``build/docs/``. MrDocs itself is never committed; see
``docs/development/cpp-api-docs.md`` for the expected local tool layout.

Examples:
    python -B scripts/generate_cpp_docs.py --target launcher
    python -B scripts/generate_cpp_docs.py --target kforge --generator adoc
    python -B scripts/generate_cpp_docs.py --target all --check
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
BUILD_DOCS = ROOT / "build" / "docs"
ROOT_COMPILE_COMMANDS = ROOT / "compile_commands.json"

TARGETS: dict[str, dict[str, Any]] = {
    "launcher": {
        "config": ROOT / "libs" / "launcher" / "mrdocs.yml",
        "database": BUILD_DOCS / "launcher" / "compile_commands.json",
        "output": BUILD_DOCS / "launcher",
        "aggregate": BUILD_DOCS / "launcher" / "all_headers.cpp",
        "test_source": "libs/launcher/tests/launcher_tests.cpp",
    },
    "kforge": {
        "config": ROOT / "docs" / "mrdocs" / "kforge.yml",
        "database": BUILD_DOCS / "kforge" / "compile_commands.json",
        "output": BUILD_DOCS / "kforge",
    },
}

GENERATORS = ("html", "adoc", "xml", "json", "no-op")
GENERATOR_IDS = {"no-op": "noop"}

# Flags whose following argument is an output path MrDocs must not reuse.
OUTPUT_FLAGS = frozenset({"-o", "/Fo", "/Fe", "/Fd", "/Yu", "-MF", "-MT", "-MQ"})
OUTPUT_FLAGS_INLINE_PREFIXES = ("/Fo", "/Fe", "/Fd", "/Yu")

# Flags whose following argument is a search path. MrDocs resolves relative
# paths in a compile command against the compilation-database directory (not
# the "directory" field), so they must be made absolute here.
PATH_FLAGS = frozenset({
    "-I", "-isystem", "-iquote", "-idirafter", "-include", "-imacros",
    "-isysroot", "--sysroot", "-F", "/I", "-iframework", "-iframeworkwithsysroot",
})
PATH_FLAGS_WITH_EQUALS = frozenset({"--sysroot", "-isysroot"})
PATH_FLAGS_INLINE_PREFIXES = ("-I", "-isystem", "-iquote", "-idirafter", "/I")

DIAGNOSTIC_RE = re.compile(r"(?m)^(?:\s*|\S.*?:\d+:\d+:\s*)(error|warning):\s")
DIAGNOSTIC_ITEM_RE = re.compile(r"(?m)^\s*\d+\)\s+\S[^\n]*?:\s")
TEST_MARKERS = ("KFORGE_TEST_TRACE_FAILURE", "test_cli_diagnostics", "test_launcher_lifecycle")


class DocsError(RuntimeError):
    """A recoverable documentation-generation failure."""


def posix_path(value: str | os.PathLike[str]) -> str:
    return str(value).replace("\\", "/")


def relative_file(entry: dict[str, Any]) -> str:
    """Return an entry's source file path relative to the repository root."""
    raw = Path(entry["file"])
    if not raw.is_absolute():
        raw = Path(entry.get("directory", ROOT)) / raw
    try:
        return posix_path(raw.resolve().relative_to(ROOT))
    except ValueError:
        return posix_path(raw.resolve())


def load_compile_commands() -> list[dict[str, Any]]:
    if not ROOT_COMPILE_COMMANDS.is_file():
        raise DocsError(
            f"missing {posix_path(ROOT_COMPILE_COMMANDS.relative_to(ROOT))}; "
            "run `xmake f -y` (or any xmake build) first to generate it"
        )
    try:
        data = json.loads(ROOT_COMPILE_COMMANDS.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise DocsError(f"cannot read {ROOT_COMPILE_COMMANDS}: {exc}") from exc
    if not isinstance(data, list) or not data:
        raise DocsError(f"{ROOT_COMPILE_COMMANDS} is empty or not a JSON array")
    return data


def clone_entry(entry: dict[str, Any], arguments: list[str], file: str | Path) -> dict[str, Any]:
    source = Path(file)
    if not source.is_absolute():
        source = ROOT / source
    return {
        "directory": str(ROOT),
        "arguments": arguments,
        "file": str(source),
    }


def absolutize_path(value: str) -> str:
    path = Path(value)
    if path.is_absolute():
        return str(path)
    return str((ROOT / path).resolve())


def normalize_arguments(arguments: list[str]) -> list[str]:
    """Make paths absolute and drop xmake's object-file placement flags."""
    normalized: list[str] = []
    index = 0
    while index < len(arguments):
        arg = arguments[index]
        index += 1

        if arg in OUTPUT_FLAGS:
            index += 1  # skip the output path
            continue
        if any(arg.startswith(prefix) and len(arg) > len(prefix)
               for prefix in OUTPUT_FLAGS_INLINE_PREFIXES):
            continue

        if arg in PATH_FLAGS:
            normalized.append(arg)
            if index < len(arguments):
                value = arguments[index]
                index += 1
                normalized.append(absolutize_path(value))
            continue
        if "=" in arg:
            flag, value = arg.split("=", 1)
            if flag in PATH_FLAGS_WITH_EQUALS:
                normalized.append(f"{flag}={absolutize_path(value)}")
                continue

        matched = False
        for prefix in PATH_FLAGS_INLINE_PREFIXES:
            if arg.startswith(prefix) and len(arg) > len(prefix):
                normalized.append(prefix + absolutize_path(arg[len(prefix):]))
                matched = True
                break
        if matched:
            continue
        normalized.append(arg)
    return normalized




def source_index(arguments: list[str], file: str | Path) -> int | None:
    """Find the positional source argument in a compile command."""
    wanted = {posix_path(file), posix_path(Path(file).name)}
    for index in range(len(arguments) - 1, -1, -1):
        candidate = posix_path(arguments[index])
        if candidate in wanted or Path(candidate).name == posix_path(Path(file).name):
            return index
    return None


def entry_for_source(entries: list[dict[str, Any]], wanted: str) -> dict[str, Any] | None:
    for entry in entries:
        if relative_file(entry) == wanted:
            return entry
    return None


def generate_launcher_database(entries: list[dict[str, Any]]) -> list[dict[str, Any]]:
    spec = TARGETS["launcher"]
    aggregate = Path(spec["aggregate"])
    aggregate.parent.mkdir(parents=True, exist_ok=True)
    aggregate.write_text(
        "// Generated by scripts/generate_cpp_docs.py for MrDocs. Do not edit.\n"
        "#include <launcher/launcher.hpp>\n",
        encoding="utf-8",
    )

    # The launcher test translation unit contains ABI-sensitive static_asserts
    # (sizeof(Launcher<BigSvc>) == sizeof(void*)) that do not hold under
    # MrDocs's own Clang/ABI. Reuse its compile flags but parse a minimal
    # aggregate header TU instead.
    test_entry = entry_for_source(entries, spec["test_source"])
    if test_entry is not None:
        chosen = test_entry
        print("  launcher: using launcher_tests.cpp compile flags with an aggregate header TU")
    else:
        # --build_tests=n leaves no launcher test entry in the database. Reuse
        # the main application flags, which already carry -Ilibs/launcher/include.
        chosen = entry_for_source(entries, "src/main.cpp")
        if chosen is None:
            chosen = next(
                (entry for entry in entries if relative_file(entry).startswith("src/")),
                None,
            )
        if chosen is None:
            raise DocsError(
                "cannot derive launcher compile flags: neither the launcher test "
                "nor a src/*.cpp entry exists in compile_commands.json"
            )
        print("  launcher: build_tests is off; using an aggregate header translation unit")

    arguments = normalize_arguments(chosen["arguments"])
    index = source_index(arguments, chosen["file"])
    if index is not None:
        arguments[index] = str(aggregate)
    else:
        arguments.append(str(aggregate))
    return [clone_entry(chosen, arguments, aggregate)]


def is_test_entry(entry: dict[str, Any]) -> bool:
    raw_arguments = entry.get("arguments") or []
    if any(marker in " ".join(raw_arguments) for marker in TEST_MARKERS):
        return True
    for index, arg in enumerate(raw_arguments[:-1]):
        if arg in {"-o", "/Fo", "/Fe", "/Fd"}:
            parts = Path(posix_path(raw_arguments[index + 1])).parts
            if any(part.startswith("test_") for part in parts):
                return True
    return False


def generate_kforge_database(entries: list[dict[str, Any]]) -> list[dict[str, Any]]:
    selected: dict[str, dict[str, Any]] = {}
    for entry in entries:
        rel = relative_file(entry)
        if not rel.startswith("src/") or rel.startswith("src/third_party/"):
            continue
        if not rel.endswith(".cpp") or is_test_entry(entry):
            continue
        arguments = normalize_arguments(entry["arguments"])
        index = source_index(arguments, entry["file"])
        source = str((ROOT / rel).resolve())
        if index is not None:
            arguments[index] = source
        else:
            arguments.append(source)
        selected.setdefault(rel, clone_entry(entry, arguments, source))

    if not selected:
        raise DocsError("no src/*.cpp entries remain after filtering compile_commands.json")
    result = [selected[key] for key in sorted(selected)]
    print(f"  kforge: kept {len(result)} src translation units")
    return result


def write_database(path: Path, entries: list[dict[str, Any]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(".json.tmp")
    temporary.write_text(json.dumps(entries, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    temporary.replace(path)


def find_mrdocs(explicit: str | None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    env = os.environ.get("MRDOCS_BIN")
    if env:
        candidates.append(Path(env))
    candidates.extend([
        ROOT / ".cache" / "mrdocs" / "bin" / "mrdocs.exe",
        ROOT / ".cache" / "mrdocs" / "bin" / "mrdocs",
    ])
    for candidate in candidates:
        if candidate.is_file():
            return candidate.resolve()

    on_path = shutil.which("mrdocs")
    if on_path:
        return Path(on_path).resolve()

    cache = ROOT / ".cache" / "mrdocs"
    if cache.is_dir():
        for candidate in sorted(cache.rglob("mrdocs.exe")) + sorted(cache.rglob("mrdocs")):
            if candidate.is_file():
                return candidate.resolve()

    raise DocsError(
        "MrDocs executable not found. Pass --mrdocs <path>, set MRDOCS_BIN, "
        "or install it under .cache/mrdocs/bin/ (see docs/development/cpp-api-docs.md)"
    )


def run_mrdocs(
    mrdocs: Path,
    target: str,
    generator: str,
    check: bool,
    strict_warnings: bool,
) -> tuple[int, str]:
    spec = TARGETS[target]
    config: Path = spec["config"]
    database: Path = spec["database"]
    output_name = "check" if generator == "no-op" else generator
    output: Path = spec["output"] / output_name
    generator_id = GENERATOR_IDS.get(generator, generator)

    if not config.is_file():
        raise DocsError(f"missing MrDocs configuration: {posix_path(config)}")

    # MrDocs does not remove stale pages from a previous run with different
    # filters, so always generate into a clean directory.
    if output.is_dir():
        shutil.rmtree(output)
    output.mkdir(parents=True, exist_ok=True)

    command = [
        str(mrdocs),
        f"--config={config}",
        f"--compilation-database={database}",
        f"--generator={generator_id}",
        f"--output={output}",
        "--warn-unknown-config-keys",
        "--error-on-empty-corpus",
    ]
    if strict_warnings:
        command.extend(["--warnings", "--warn-as-error"])

    print(f"  running: {' '.join(command)}")
    environment = os.environ.copy()
    environment.setdefault("NO_COLOR", "1")
    completed = subprocess.run(
        command,
        cwd=ROOT,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        env=environment,
    )
    transcript = completed.stdout + completed.stderr
    if transcript:
        print(transcript, end="" if transcript.endswith("\n") else "\n")
    return completed.returncode, transcript


def summarize_diagnostics(target: str, transcript: str) -> tuple[int, int]:
    errors = 0
    warnings = 0
    for match in DIAGNOSTIC_RE.finditer(transcript):
        if match.group(1) == "error":
            errors += 1
        else:
            warnings += 1
    # MrDocs summarises symbol diagnostics as numbered items ("1) foo: ... is
    # undocumented") instead of "warning:" lines; count them as warnings too.
    warnings += len(DIAGNOSTIC_ITEM_RE.findall(transcript))
    print(f"  {target}: {errors} error line(s), {warnings} warning line(s)")
    return errors, warnings


def parse_arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Generate MrDocs C++ API reference documentation.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    parser.add_argument(
        "--target",
        choices=("launcher", "kforge", "all"),
        default="all",
        help="documentation target(s) to generate (default: all)",
    )
    parser.add_argument(
        "--generator",
        choices=GENERATORS,
        default="html",
        help="MrDocs output generator (default: html)",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="extract and validate only; equivalent to --generator no-op",
    )
    parser.add_argument(
        "--mrdocs",
        metavar="PATH",
        help="path to the MrDocs executable (default: MRDOCS_BIN, .cache/mrdocs/bin, PATH)",
    )
    parser.add_argument(
        "--strict-warnings",
        action="store_true",
        help="make MrDocs warnings fatal for this run",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_arguments(sys.argv[1:] if argv is None else argv)
    generator = "no-op" if args.check else args.generator
    targets = list(TARGETS) if args.target == "all" else [args.target]

    print(f"MrDocs documentation: targets={','.join(targets)} generator={generator}")
    try:
        mrdocs = find_mrdocs(args.mrdocs)
        print(f"  mrdocs: {mrdocs}")
        entries = load_compile_commands()
        BUILD_DOCS.mkdir(parents=True, exist_ok=True)

        for target in targets:
            print(f"[{target}]")
            if target == "launcher":
                database = generate_launcher_database(entries)
            else:
                database = generate_kforge_database(entries)
            write_database(TARGETS[target]["database"], database)
            print(
                "  database: "
                f"{posix_path(TARGETS[target]['database'].relative_to(ROOT))} "
                f"({len(database)} entries)"
            )

            returncode, transcript = run_mrdocs(
                mrdocs, target, generator, args.check, args.strict_warnings
            )
            errors, warnings = summarize_diagnostics(target, transcript)
            if returncode != 0:
                raise DocsError(f"MrDocs failed for target {target} with exit code {returncode}")
            if errors or (args.strict_warnings and warnings):
                raise DocsError(f"MrDocs reported diagnostics for target {target}")
            if generator != "no-op":
                print(
                    "  output: "
                    f"{posix_path((TARGETS[target]['output'] / generator).relative_to(ROOT))}"
                )

        print("MrDocs documentation succeeded.")
        return 0
    except DocsError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
