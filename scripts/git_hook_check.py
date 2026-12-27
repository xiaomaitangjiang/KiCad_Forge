#!/usr/bin/env python3
"""Local Git hook checks for KiCad_Forge (BW-001..005, CC-001..003, CI-022).

Invoked by `.githooks/pre-commit` and `.githooks/commit-msg`.
Stdlib-only so it runs consistently across Windows Git Bash, MSYS2, Linux, and macOS.
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

PROTECTED_BRANCHES = frozenset({"main", "release"})
CONVENTIONAL_RE = re.compile(
    r"^(feat|fix|build|ci|docs|refactor|perf|test|style|chore|revert)(\([^)]+\))?!?: (.+)$"
)
AUTO_COMMIT_PREFIXES = ("Merge ", 'Revert "', "fixup! ", "squash! ")
VAGUE_SUMMARIES = frozenset({
    "优化代码",
    "更新内容",
    "完善功能",
    "修改bug",
    "修改 bug",
    "修复bug",
    "修复 bug",
    "优化",
    "更新文档",
    "验证 CI",
    "验证ci",
    "test ci",
    "update",
    "wip",
})
UNIT_TEST_GLOB_RE = re.compile(r"^webui/tests/unit/[^/]+\.test\.(?:js|mjs|ts|tsx)$")
SOURCE_REPLACE_RE = re.compile(r"\bsource\.replace\s*\(")


def run_git(*args: str) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(
        ["git", "-C", str(ROOT), *args],
        check=False,
        capture_output=True,
    )


def strip_leading_emoji(text: str) -> str:
    idx = 0
    while idx < len(text):
        ch = text[idx]
        if ch.isalnum() or "\u4e00" <= ch <= "\u9fff":
            break
        idx += 1
    return text[idx:].strip()


def check_pre_commit() -> int:
    errors: list[str] = []

    branch_res = run_git("symbolic-ref", "--short", "-q", "HEAD")
    branch = branch_res.stdout.decode("utf-8", "replace").strip() if branch_res.returncode == 0 else ""
    if branch in PROTECTED_BRANCHES and os.environ.get("ALLOW_PROTECTED_COMMIT") != "1":
        errors.append(
            f"[BW-001] Direct commits on protected branch '{branch}' are blocked. "
            "Create a topic branch (e.g. git switch -c feat/<topic> main) or set ALLOW_PROTECTED_COMMIT=1 for authorized maintenance."
        )

    staged_res = run_git("diff", "--cached", "--name-only", "--diff-filter=ACMRD")
    if staged_res.returncode != 0:
        errors.append("Failed to inspect staged files via git diff --cached.")
        staged_files: list[str] = []
    else:
        staged_files = [
            line.strip().replace("\\", "/")
            for line in staged_res.stdout.decode("utf-8", "replace").splitlines()
            if line.strip()
        ]

    spec_files = [p for p in staged_files if p.startswith("docs/specs/")]
    if spec_files and os.environ.get("ALLOW_SPEC_EDIT") != "1":
        errors.append(
            "[BW-004] Staged changes modify docs/specs/ ("
            + ", ".join(spec_files)
            + "). Obtain explicit user approval and commit with ALLOW_SPEC_EDIT=1."
        )

    added_or_mod_res = run_git("diff", "--cached", "--name-only", "--diff-filter=ACM")
    if added_or_mod_res.returncode == 0:
        for rel_path in added_or_mod_res.stdout.decode("utf-8", "replace").splitlines():
            rel = rel_path.strip().replace("\\", "/")
            if not UNIT_TEST_GLOB_RE.match(rel):
                continue
            blob = run_git("show", f":{rel}")
            if blob.returncode != 0:
                continue
            text = blob.stdout.decode("utf-8", "replace")
            if "createServer" in text and "renderToStaticMarkup" in text:
                errors.append(
                    f"[BW-005] Staged unit test '{rel}' uses Vite createServer + renderToStaticMarkup SSR regex testing."
                )
            if SOURCE_REPLACE_RE.search(text):
                errors.append(
                    f"[BW-005] Staged unit test '{rel}' patches source code with source.replace(...)."
                )

    layout_res = subprocess.run(
        [sys.executable, "-B", str(ROOT / "scripts" / "check_repository_layout.py")],
        cwd=str(ROOT),
        check=False,
    )
    if layout_res.returncode != 0:
        errors.append("[layout] scripts/check_repository_layout.py failed.")

    if errors:
        for msg in errors:
            print(msg, file=sys.stderr)
        return 1
    return 0


def check_commit_msg(msg_path: Path) -> int:
    try:
        raw = msg_path.read_text(encoding="utf-8")
    except OSError as exc:
        print(f"[commit-msg] Cannot read commit message file: {exc}", file=sys.stderr)
        return 1

    subject = ""
    for line in raw.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        subject = stripped
        break

    if not subject:
        print("[CC-002] Commit message subject is empty.", file=sys.stderr)
        return 1

    if subject.startswith(AUTO_COMMIT_PREFIXES):
        return 0

    if "???" in subject:
        print(
            f"[CI-022] Commit subject contains '???' encoding corruption: {subject}",
            file=sys.stderr,
        )
        return 1

    match = CONVENTIONAL_RE.match(subject)
    if not match:
        print(
            "[CC-002] Commit subject must follow Conventional Commits "
            "'type(scope): description' (types: feat, fix, build, ci, docs, refactor, perf, test, style, chore, revert).\n"
            f"  Got: {subject}",
            file=sys.stderr,
        )
        return 1

    desc = strip_leading_emoji(match.group(3))
    if desc.lower() in VAGUE_SUMMARIES or desc in VAGUE_SUMMARIES:
        print(
            f"[CC-003] Commit subject summary is too vague: '{desc}'. Describe the actual capability or fix.",
            file=sys.stderr,
        )
        return 1

    return 0


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print("Usage: git_hook_check.py <pre-commit|commit-msg> [msg_file]", file=sys.stderr)
        return 2
    cmd = argv[1]
    if cmd == "pre-commit":
        return check_pre_commit()
    if cmd == "commit-msg":
        if len(argv) < 3:
            print("commit-msg requires the message file path.", file=sys.stderr)
            return 2
        return check_commit_msg(Path(argv[2]))
    print(f"Unknown hook subcommand: {cmd}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
