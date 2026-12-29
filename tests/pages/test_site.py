"""Offline release fixtures and public site contracts."""
from contextlib import chdir
from pathlib import Path
from tempfile import TemporaryDirectory
import json
import unittest
from unittest.mock import call, patch

from scripts import build_pages as site
from scripts import pages_release as releases


def fixture(version="1.2.0", day=9):
    tag = "v" + version
    names = [f"KiCad_Forge-{target}-{version}.{suffix}" for target, suffix in [
        ("linux-x86_64", "deb"), ("mingw-x86_64", "exe"), ("macosx-arm64", "dmg"),
        ("linux-x86_64", "tar.gz"), ("mingw-x86_64", "zip"), ("macosx-x86_64", "dmg")]]
    names.extend(["SHA256SUMS.txt", "symbols-macos-arm64.tar.gz"])
    return dict(tag_name=tag, id=day, published_at=f"2026-12-{day:02d}T12:00:00Z",
                draft=False, prerelease=False, html_url=f"{releases.BASE}/tag/{tag}",
                body="<script>bad()</script>", assets=[
                    dict(id=i, name=name, state="uploaded", size=38_100_000 + i * 1_000_000,
                         browser_download_url=f"{releases.BASE}/download/{tag}/{name}")
                    for i, name in enumerate(names)])


class Pages(unittest.TestCase):
    def test_version_switch(self):
        for version, day in [("1.2.0", 9), ("1.3.0", 12)]:
            item = fixture(version, day)
            with TemporaryDirectory() as temp:
                out = Path(temp) / "site"
                site.build(dict(latest=item, history=[item]), out)
                page = (out / "index.html").read_text(encoding="utf8")
                self.assertEqual(page.count(f"/download/v{version}/"), 7)
                self.assertIn(item["published_at"][:10], page)
                for asset in item["assets"][:6]:
                    self.assertIn(asset["browser_download_url"], page)
                    self.assertIn(f'{asset["size"] / 1_000_000:.1f} MB', page)
                self.assertNotIn("symbols-macos", page)
                self.assertNotIn("C403697", page)
                guide = (out / "guide.html").read_text(encoding="utf8")
                self.assertIn("C403697", guide)
                self.assertIn('href="#git"', guide)
                self.assertIn('id="git"', guide)
                self.assertIn("git add -A", guide)
                for name in ("git-changes", "git-diff", "git-commit", "git-history"):
                    self.assertIn(f'src="{name}.png"', guide)
                    self.assertTrue((out / f"{name}.png").is_file())
                self.assertIn('href="#remote"', guide)
                self.assertIn('id="remote"', guide)
                self.assertIn("免责声明", guide)
                for name in ("bind", "push", "pull", "resolve"):
                    self.assertIn(f'src="git-{name}.png"', guide)
                notes = (out / "releases.html").read_text(encoding="utf8")
                self.assertIn("&lt;script&gt;", notes)
                self.assertNotIn("<script>", notes)
                (out / "target.png").unlink()
                with self.assertRaisesRegex(ValueError, "target.png"):
                    site.validate(out)

    def test_bad_downloads_abort(self):
        for change in ("duplicate", "missing", "empty", "wrong", "pending", "draft", "prerelease"):
            item = fixture()
            assets = item["assets"]
            if change == "duplicate":
                assets.append(assets[0])
            elif change == "missing":
                assets.pop(-2)
            elif change == "empty":
                assets[0]["size"] = 0
            elif change == "wrong":
                assets[0]["browser_download_url"] = "https://example.com/fake"
            elif change == "pending":
                assets[0]["state"] = "new"
            else:
                item[change] = True
            with self.subTest(change=change), self.assertRaises(ValueError):
                site.downloads(item)

    def test_history_is_stable_and_unique(self):
        latest = fixture()
        older = fixture("1.1.0", 2)
        items = [older, dict(fixture(day=10), draft=True), latest,
                 dict(fixture(day=11), prerelease=True), latest]
        with patch.object(releases, "api", side_effect=[latest, items, latest, items]):
            data = releases.collect()
            self.assertEqual([x["id"] for x in data["history"]], [9, 2])
            latest["assets"][0]["download_count"] = 90
            self.assertEqual(releases.digest(data), releases.digest(releases.collect()))
        self.assertNotIn("/download/", site.downloads(None))
        self.assertIn("未附", site.notes({"history": [dict(latest, body=None)]}))

    def test_collect_paginates_and_orders_recent_history(self):
        latest = fixture(day=20)
        # Release IDs and API order deliberately differ from publication order.
        page1 = [
            dict(fixture(day=18), id=900),
            dict(fixture(day=25), draft=True),
            latest,
            dict(fixture(day=24), prerelease=True),
            fixture(day=16),
            fixture(day=14),
        ]
        page1.extend(dict(fixture(day=1), id=2000 + i) for i in range(100 - len(page1)))
        page2 = [fixture(day=19), fixture(day=17), fixture(day=15), dict(latest),
                 dict(fixture(day=26), published_at=None)]
        with patch.object(releases, "api", side_effect=[latest, page1, page2]) as api:
            data = releases.collect()
        self.assertEqual(api.call_args_list, [
            call("releases/latest"),
            call("releases?per_page=100&page=1"),
            call("releases?per_page=100&page=2"),
        ])
        self.assertEqual([entry["id"] for entry in data["history"]], [20, 19, 900, 17, 16])
        self.assertEqual(data["latest"]["id"], latest["id"])

    def test_reject_latest_outside_history(self):
        with patch.object(releases, "api", side_effect=[fixture(), [fixture(day=2)]]):
            with self.assertRaisesRegex(ValueError, "Inconsistent latest release"):
                releases.collect()

    def test_empty_releases(self):
        items = [dict(fixture(day=10), draft=True), dict(fixture(day=11), prerelease=True)]
        with patch.object(releases, "api", side_effect=[None, items]):
            data = releases.collect()
        self.assertEqual(data, {"latest": None, "history": []})

    def test_missing_latest_with_history(self):
        items = [dict(fixture(day=10), draft=True), fixture(), dict(fixture(day=11), prerelease=True)]
        with patch.object(releases, "api", side_effect=[None, items]):
            with self.assertRaisesRegex(ValueError, "Latest release unavailable"):
                releases.collect()

    def test_reject_stale_snapshot_and_recover(self):
        old = releases.snapshot_key("abc", fixture())
        with self.assertRaises(ValueError):
            releases.snapshot_key("def", fixture(), old)
        with self.assertRaises(ValueError):
            releases.snapshot_key("abc", fixture("1.3.0"), old)
        self.assertEqual(releases.snapshot_key("abc", fixture(), old), old)

    def test_retry_timeout_without_publishing_bad_data(self):
        import subprocess
        with patch.object(releases, "collect", side_effect=[
            subprocess.TimeoutExpired("gh", 45), {"latest": None, "history": []}
        ]) as collect, patch.object(releases.time, "sleep"), patch.object(
            releases.subprocess, "check_output", return_value="abc"
        ), patch.dict(releases.os.environ, {}, clear=True), patch(
            "sys.argv", ["pages_release", "--check", releases.snapshot_key("abc", {"latest": None, "history": []})]
        ):
            releases.main()
            self.assertEqual(collect.call_count, 2)

    def test_retry_exhaustion_propagates_and_preserves_snapshot(self):
        snapshot = b'{"latest": null, "history": []}\n'
        with TemporaryDirectory() as temp, chdir(temp):
            target = Path("build/releases.json")
            target.parent.mkdir()
            target.write_bytes(snapshot)
            with (
                patch.object(releases, "collect", side_effect=RuntimeError("collector unavailable")) as collect,
                patch.object(releases.time, "sleep"),
                patch.object(releases.subprocess, "check_output", return_value="abc"),
                patch.dict(releases.os.environ, {}, clear=True),
                patch("sys.argv", ["pages_release"]),
            ):
                with self.assertRaisesRegex(RuntimeError, "collector unavailable"):
                    releases.main()
            self.assertEqual(collect.call_count, 3)
            self.assertEqual(target.read_bytes(), snapshot)

    def test_publication_gate(self):
        run = dict(head_repository={"full_name": releases.REPO}, head_branch="release", conclusion="success")
        job = dict(name="Publish the requested Release", conclusion="success")
        self.assertTrue(releases.published(run, [job]))
        self.assertTrue(releases.eligible({"ref": "refs/heads/main"}))
        for result in ["skipped", "cancelled", "failure"]:
            self.assertFalse(releases.published(run, [dict(job, conclusion=result)]))
        self.assertFalse(releases.published(dict(run, head_branch="main"), [job]))
        self.assertFalse(releases.published(dict(run, head_repository={"full_name": "other"}), [job]))


if __name__ == "__main__":
    release = fixture()
    Path("build").mkdir(exist_ok=True)
    Path("build/releases.json").write_text(json.dumps(dict(latest=release, history=[release])))
