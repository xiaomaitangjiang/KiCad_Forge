"""Collect public release metadata. Rendering never needs GitHub credentials."""
import argparse
import base64
import hashlib
from html import escape
import json
import os
from pathlib import Path
import subprocess
import time

REPO = "xiaomaitangjiang/KiCad_Forge"
BASE = f"https://github.com/{REPO}/releases"


def api(path):
    result = subprocess.run(["gh", "api", f"repos/{REPO}/{path}"],
                            capture_output=True, encoding="utf-8", timeout=45)
    if result.returncode:
        if path == "releases/latest" and "HTTP 404" in result.stderr:
            return None
        raise RuntimeError(result.stderr.strip())
    return json.loads(result.stdout)


def stable(item):
    return not item["draft"] and not item["prerelease"] and bool(item["published_at"])


def collect():
    latest = api("releases/latest")
    history = {}
    page = 1
    while True:
        items = api(f"releases?per_page=100&page={page}")
        for item in items:
            if stable(item):
                history[item["id"]] = item
        if len(items) < 100:
            break
        page += 1
    if latest and (not stable(latest) or latest["id"] not in history):
        raise ValueError("Inconsistent latest release")
    if not latest and history:
        raise ValueError("Latest release unavailable")
    ordered = sorted(history.values(), key=lambda x: x["published_at"], reverse=True)

    def summary(item):
        return {key: item[key] for key in ("id", "tag_name", "html_url", "published_at",
                                           "body", "draft", "prerelease")}

    # Exclude volatile download counts and unrelated uploader metadata.
    current = summary(latest) if latest else None
    if current:
        current["assets"] = sorted(
            [{key: asset[key] for key in ("name", "size", "state", "browser_download_url", "id")}
             for asset in latest["assets"]], key=lambda a: a["id"])
    return {"latest": current, "history": [summary(item) for item in ordered[:5]]}


def published(run, jobs):
    return (run["conclusion"] == "success" and run["head_branch"] == "release"
            and run["head_repository"]["full_name"] == REPO
            and any(j["name"] == "Publish the requested Release" and
                    j["conclusion"] == "success" for j in jobs))


def eligible(event):
    run = event.get("workflow_run")
    if not run:
        return True
    if run["name"] == "Pages release signal":
        return run["conclusion"] == "success" and run["event"] == "release"
    jobs = api(f"actions/runs/{run['id']}/attempts/{run['run_attempt']}/jobs?per_page=100")
    if not published(run, jobs["jobs"]):
        return False
    version = api("contents/VERSION?ref=" + run["head_sha"])
    tag = "v" + base64.b64decode(version["content"]).decode("ascii").strip()
    release = api("releases/tags/" + tag)
    return stable(release) and release["target_commitish"] == run["head_sha"]


def digest(snapshot):
    return hashlib.sha256(json.dumps(snapshot, sort_keys=True).encode()).hexdigest()


def snapshot_key(sha, data, expected=None):
    key = sha + "-" + digest(data)
    if expected and expected != key:
        raise ValueError("Stale release snapshot")
    return key


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", help="Expected source and release digest")
    parser.add_argument("--gate", action="store_true")
    args = parser.parse_args()
    if args.gate and not eligible(json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_text())):
        print("No successful release to publish")
        return
    for attempt in range(3):
        try:
            sha = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
            if os.getenv("GITHUB_ACTIONS") and api("commits/main")["sha"] != sha:
                raise ValueError("main changed during build")
            data = collect()
            if data["latest"]:
                from build_pages import packages
                packages(data["latest"])
            key = snapshot_key(sha, data, args.check)
            break
        except (RuntimeError, ValueError, subprocess.TimeoutExpired):
            if attempt == 2:
                if os.getenv("GITHUB_STEP_SUMMARY"):
                    import sys
                    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
                        print("Release validation failed:", escape(str(sys.exception())), file=summary)
                raise
            time.sleep(5 * (attempt + 1))
    print(key)
    if not args.check:
        Path("build").mkdir(exist_ok=True)
        Path("build/releases.json").write_text(json.dumps(data), encoding="utf8")
        if os.getenv("GITHUB_OUTPUT"):
            with open(os.environ["GITHUB_OUTPUT"], "a") as out:
                print("key=" + key, file=out)
            with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
                latest = data["latest"] or {}
                print(f"Source and snapshot `{key}` · Release {latest.get('id')} {latest.get('tag_name')}", file=summary)


if __name__ == "__main__":
    main()
