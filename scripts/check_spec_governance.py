#!/usr/bin/env python3
"""Automated spec, workflow, PR, and test-charter governance checks.

Enforces:
  * CI-001..005, CI-010, CI-013: workflow `run-name`, job `name`, and protected
    required status check names in `.github/workflows/{ci,release}.yml`.
  * CI-020, CI-022, BW-002: PR title and branch prefix on pull_request events.
  * BW-005: bans Vite SSR regex tests, `source.replace(...)` mocks, and `dist/`
    grep tests in `webui/tests/unit/`.

Stdlib-only Python 3. Run locally or in CI:
    python -B scripts/check_spec_governance.py
"""

from __future__ import annotations

import json
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

WORKFLOW_FILES = (
    ROOT / ".github" / "workflows" / "ci.yml",
    ROOT / ".github" / "workflows" / "release.yml",
)

FORBIDDEN_RUN_NAME_TOKENS = (
    "pull_request.title",
    "head_commit.message",
    "needs.",
    "steps.",
    "jobs.",
    "env.",
)

EXPECTED_PROTECTED_FRONTEND_JOB_NAME = "Plugin SDK, types and frontend regressions"
EXPECTED_PROTECTED_BUILD_JOB_NAME = "${{ matrix.platform.name }} / ${{ matrix.mode }}"
EXPECTED_PROTECTED_PLATFORMS = (
    "linux-x64",
    "windows-x64",
    "macos-arm64",
    "macos-x64",
)

BRANCH_PREFIX_RE = re.compile(
    r"^(feat|fix|refactor|test|ci|docs|chore|hotfix)/[A-Za-z0-9._/-]+$"
)
PR_TITLE_RE = re.compile(
    r"^(feat|fix|build|ci|docs|refactor|perf|test|style|chore|revert)(\([^)]+\))?!?: (.+)$"
)
TUTORIAL_TITLE_PREFIXES = ("说明如何", "如何", "关于")
VAGUE_PR_SUMMARIES = frozenset({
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

# Historical legacy allowlist cleared in Phase 1 (test/prune-and-consolidate-suites).
LEGACY_SSR_UNIT_ALLOWLIST = frozenset({
    "footprint-matching-ui.test.mjs",
    "plugins-and-settings-ui.test.mjs",
    "problems-and-exempt-ui.test.mjs",
    "sidebar-types-ui.test.mjs",
    "status-ui.test.mjs",
    "symbol-table-slots.test.mjs",
})
LEGACY_DIST_GREP_ALLOWLIST = frozenset({
    "host-dist-deps.test.mjs",
    "plugin-bundles.test.mjs",
})

SOURCE_REPLACE_RE = re.compile(r"\bsource\.replace\s*\(")
DIST_GREP_RE = re.compile(
    r"(?:new\s+URL\s*\(\s*['\"]\.\./\.\./dist/|['\"]dist['\"]\s*,\s*['\"]index\.js['\"]|readFileSync\([^)]*\b(?:webui/dist|examples/plugins/[^'\"]+/dist)\b)"
)


def strip_leading_emoji(text: str) -> str:
    idx = 0
    while idx < len(text):
        ch = text[idx]
        if ch.isalnum() or "\u4e00" <= ch <= "\u9fff":
            break
        idx += 1
    return text[idx:].strip()


def extract_top_level_scalar(lines: list[str], key: str) -> str | None:
    prefix = f"{key}:"
    for i, raw in enumerate(lines):
        if raw.startswith(" ") or raw.startswith("\t") or raw.lstrip().startswith("#"):
            continue
        if not raw.startswith(prefix):
            continue
        rest = raw[len(prefix):].strip()
        if rest in (">-", ">", "|-", "|", ">+", "|+"):
            collected: list[str] = []
            j = i + 1
            while j < len(lines):
                nxt = lines[j]
                if not nxt.strip():
                    collected.append("")
                    j += 1
                    continue
                if not nxt.startswith((" ", "\t")):
                    break
                collected.append(nxt.strip())
                j += 1
            return " ".join(part for part in collected if part)
        return rest.strip("\"'")
    return None


def extract_jobs(lines: list[str]) -> dict[str, dict[str, str]]:
    jobs: dict[str, dict[str, str]] = {}
    in_jobs = False
    current_job: str | None = None
    for raw in lines:
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        indent = len(raw) - len(raw.lstrip(" "))
        if indent == 0:
            in_jobs = raw.startswith("jobs:")
            current_job = None
            continue
        if not in_jobs:
            continue
        if indent == 2 and stripped.endswith(":"):
            current_job = stripped[:-1].strip()
            jobs[current_job] = {}
            continue
        if indent == 4 and current_job is not None and stripped.startswith("name:"):
            value = stripped[len("name:"):].strip().strip("\"'")
            jobs[current_job]["name"] = value
    return jobs


def check_workflows() -> list[str]:
    errors: list[str] = []
    for wf_path in WORKFLOW_FILES:
        rel = wf_path.relative_to(ROOT).as_posix()
        if not wf_path.is_file():
            errors.append(f"[CI-001] Missing workflow file: {rel}")
            continue
        content = wf_path.read_text(encoding="utf-8")
        lines = content.splitlines()

        run_name = extract_top_level_scalar(lines, "run-name")
        if not run_name:
            errors.append(f"[CI-001] {rel} must declare a top-level 'run-name'.")
        else:
            for token in FORBIDDEN_RUN_NAME_TOKENS:
                if token in run_name:
                    errors.append(
                        f"[CI-003] {rel} run-name must not reference '{token}': {run_name}"
                    )

        jobs = extract_jobs(lines)
        if not jobs:
            errors.append(f"[CI-010] {rel} declares no jobs.")
        for job_id, meta in jobs.items():
            if not meta.get("name"):
                errors.append(
                    f"[CI-010] {rel} job '{job_id}' must explicitly declare 'name'."
                )

        if wf_path.name == "ci.yml":
            fe_name = jobs.get("frontend", {}).get("name")
            if fe_name != EXPECTED_PROTECTED_FRONTEND_JOB_NAME:
                errors.append(
                    f"[CI-013] ci.yml frontend job name must stay "
                    f"'{EXPECTED_PROTECTED_FRONTEND_JOB_NAME}', got '{fe_name}'."
                )
            build_name = jobs.get("build", {}).get("name")
            if build_name != EXPECTED_PROTECTED_BUILD_JOB_NAME:
                errors.append(
                    f"[CI-013] ci.yml build job name must stay "
                    f"'{EXPECTED_PROTECTED_BUILD_JOB_NAME}', got '{build_name}'."
                )
            if "mode: [debug]" not in content:
                errors.append(
                    "[CI-013] ci.yml build matrix must preserve 'mode: [debug]'."
                )
            for plat_name in EXPECTED_PROTECTED_PLATFORMS:
                if f"name: {plat_name}" not in content:
                    errors.append(
                        f"[CI-013] ci.yml build matrix missing protected platform '{plat_name}'."
                    )

    return errors


def check_pr_metadata() -> list[str]:
    if os.environ.get("GITHUB_EVENT_NAME") != "pull_request":
        return []

    errors: list[str] = []
    head_ref = os.environ.get("GITHUB_HEAD_REF", "").strip()
    base_ref = os.environ.get("GITHUB_BASE_REF", "").strip()
    pr_title = os.environ.get("PR_TITLE", "").strip()

    event_path = os.environ.get("GITHUB_EVENT_PATH", "").strip()
    if not pr_title and event_path and Path(event_path).is_file():
        try:
            payload = json.loads(Path(event_path).read_text(encoding="utf-8"))
            pr_obj = payload.get("pull_request") or {}
            pr_title = str(pr_obj.get("title") or "").strip()
            if not head_ref:
                head_ref = str((pr_obj.get("head") or {}).get("ref") or "").strip()
            if not base_ref:
                base_ref = str((pr_obj.get("base") or {}).get("ref") or "").strip()
        except (OSError, ValueError) as exc:
            errors.append(f"[CI-020] Failed to read GITHUB_EVENT_PATH: {exc}")

    if head_ref:
        allowed_release_source = base_ref == "release" and (
            head_ref == "main" or head_ref.startswith("hotfix/")
        )
        if not allowed_release_source and not BRANCH_PREFIX_RE.match(head_ref):
            errors.append(
                f"[BW-002] PR head branch '{head_ref}' must match "
                "feat|fix|refactor|test|ci|docs|chore|hotfix/<topic>."
            )

    if pr_title:
        if "???" in pr_title:
            errors.append(
                f"[CI-022] PR title contains '???' encoding corruption: {pr_title}"
            )
        match = PR_TITLE_RE.match(pr_title)
        if not match:
            errors.append(
                f"[CI-020] PR title must follow Conventional Commits 'type(scope): description': {pr_title}"
            )
        else:
            desc = strip_leading_emoji(match.group(3))
            if any(desc.startswith(prefix) for prefix in TUTORIAL_TITLE_PREFIXES):
                errors.append(
                    f"[CI-020] PR title must describe the change rather than a tutorial heading: {pr_title}"
                )
            if desc.lower() in VAGUE_PR_SUMMARIES or desc in VAGUE_PR_SUMMARIES:
                errors.append(
                    f"[CI-020] PR title summary is too vague: '{desc}'."
                )

    return errors


def check_unit_test_charter() -> list[str]:
    errors: list[str] = []
    unit_dir = ROOT / "webui" / "tests" / "unit"
    if not unit_dir.is_dir():
        return errors

    for test_file in sorted(unit_dir.iterdir()):
        if not test_file.is_file():
            continue
        name = test_file.name
        if not re.search(r"\.test\.(?:js|mjs|ts|tsx)$", name):
            continue
        text = test_file.read_text(encoding="utf-8", errors="replace")

        if name not in LEGACY_SSR_UNIT_ALLOWLIST:
            if "createServer" in text and (
                "renderToStaticMarkup" in text or "ssrLoadModule" in text
            ):
                errors.append(
                    f"[BW-005] Unit test '{name}' starts Vite createServer for SSR/regex assertions."
                )
            if SOURCE_REPLACE_RE.search(text):
                errors.append(
                    f"[BW-005] Unit test '{name}' patches source code with source.replace(...)."
                )

        if name not in LEGACY_DIST_GREP_ALLOWLIST and DIST_GREP_RE.search(text):
            errors.append(
                f"[BW-005] Unit test '{name}' greps built dist/bundle artifacts via readFileSync."
            )

    return errors


def main() -> int:
    errors: list[str] = []
    errors.extend(check_workflows())
    errors.extend(check_pr_metadata())
    errors.extend(check_unit_test_charter())

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1

    print("spec governance: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
