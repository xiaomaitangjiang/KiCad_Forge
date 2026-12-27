"""Tests for Git remote, clone, branch, merge, rebase, and PR operations."""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

PLUGIN_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if PLUGIN_DIR not in sys.path:
    sys.path.insert(0, PLUGIN_DIR)

import git_ops
import plugin


def _file_url(path):
    return pathlib.Path(os.path.abspath(path)).as_uri()


def _configure_user(repo):
    subprocess.run([plugin.GIT_EXECUTABLE, "config", "user.name", "Test User"], cwd=repo, check=True)
    subprocess.run([plugin.GIT_EXECUTABLE, "config", "user.email", "test@local.invalid"], cwd=repo, check=True)
    subprocess.run([plugin.GIT_EXECUTABLE, "config", "commit.gpgsign", "false"], cwd=repo, check=True)


class GitRemoteOpsTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="kf_git_remote_")
        self.root = self.tmp.name
        self.bare = os.path.join(self.root, "remote.git")
        subprocess.run(
            [plugin.GIT_EXECUTABLE, "init", "--bare", "-b", "main", self.bare],
            check=True, capture_output=True, text=True,
        )
        self.bare_url = _file_url(self.bare)
        self.orig_manifest = plugin._api_manifest
        plugin._api_manifest = lambda root, target: (None, "offline")

    def tearDown(self):
        plugin._api_manifest = self.orig_manifest
        self.tmp.cleanup()

    def _init_repo_and_push(self, name="work1"):
        work = os.path.join(self.root, name)
        os.makedirs(work, exist_ok=True)
        with open(os.path.join(work, "part.txt"), "w", encoding="utf-8") as f:
            f.write("v1\n")
        res = plugin.do_init(work, initial_branch="main", remote_url=self.bare_url)
        self.assertTrue(res["ok"], res)
        _configure_user(work)
        if not res.get("committed"):
            c = plugin.do_commit(work, "initial")
            self.assertTrue(c["ok"], c)
        p = plugin.action_push({"target_library": work, "set_upstream": True})
        self.assertTrue(p["ok"], p)
        return work

    def test_clone_validation_and_success(self):
        bad_url = plugin.action_clone({"url": "--upload-pack=evil", "destination": os.path.join(self.root, "c0")})
        self.assertFalse(bad_url["ok"])
        self.assertEqual(bad_url["code"], "invalid_url")

        bad_scheme = plugin.action_clone({"url": "ftp" + "://host.invalid/repo.git", "destination": os.path.join(self.root, "c1")})
        self.assertFalse(bad_scheme["ok"])
        self.assertEqual(bad_scheme["code"], "invalid_url")

        self._init_repo_and_push("seed")

        non_empty = os.path.join(self.root, "non_empty")
        os.makedirs(non_empty)
        with open(os.path.join(non_empty, "keep.txt"), "w", encoding="utf-8") as f:
            f.write("important\n")
        refused = plugin.action_clone({"url": self.bare_url, "destination": non_empty})
        self.assertFalse(refused["ok"])
        self.assertEqual(refused["code"], "destination_not_empty")
        self.assertTrue(os.path.isfile(os.path.join(non_empty, "keep.txt")))

        empty_dir = os.path.join(self.root, "empty_dest")
        os.makedirs(empty_dir)
        cloned = plugin.action_clone({"url": self.bare_url, "destination": empty_dir, "branch": "main"})
        self.assertTrue(cloned["ok"], cloned)
        self.assertTrue(os.path.isfile(os.path.join(empty_dir, "part.txt")))
        st = plugin.do_status(empty_dir)
        self.assertTrue(st["initialized"])
        self.assertEqual(st["branch"], "main")
        self.assertEqual(st["ahead"], 0)
        self.assertEqual(st["behind"], 0)
        self.assertEqual(len(st["remotes"]), 1)

    def test_remote_and_branch_management(self):
        work = self._init_repo_and_push("rb_work")
        r_list = plugin.action_remote({"target_library": work, "op": "list"})
        self.assertTrue(r_list["ok"])
        self.assertEqual(r_list["remotes"][0]["name"], "origin")

        r_add = plugin.action_remote({
            "target_library": work, "op": "add", "name": "upstream",
            "url": "https" + "://git.invalid/org/kicad-lib.git",
        })
        self.assertTrue(r_add["ok"], r_add)
        self.assertEqual(len(r_add["remotes"]), 2)

        r_rm = plugin.action_remote({"target_library": work, "op": "remove", "name": "upstream"})
        self.assertTrue(r_rm["ok"], r_rm)
        self.assertEqual(len(r_rm["remotes"]), 1)

        b_create = plugin.action_branch({"target_library": work, "op": "create", "name": "feat/resistors"})
        self.assertTrue(b_create["ok"], b_create)
        self.assertEqual(b_create["current"], "feat/resistors")

        b_switch = plugin.action_branch({"target_library": work, "op": "checkout", "name": "main"})
        self.assertTrue(b_switch["ok"], b_switch)
        self.assertEqual(b_switch["current"], "main")

    def test_fetch_pull_push_non_ff_and_merge_conflict_abort(self):
        w1 = self._init_repo_and_push("w1")
        w2 = os.path.join(self.root, "w2")
        c = plugin.action_clone({"url": self.bare_url, "destination": w2})
        self.assertTrue(c["ok"], c)
        _configure_user(w2)

        with open(os.path.join(w1, "part.txt"), "w", encoding="utf-8") as f:
            f.write("from_w1\n")
        self.assertTrue(plugin.do_commit(w1, "w1 update")["ok"])
        self.assertTrue(plugin.action_push({"target_library": w1})["ok"])

        with open(os.path.join(w2, "part.txt"), "w", encoding="utf-8") as f:
            f.write("from_w2\n")
        self.assertTrue(plugin.do_commit(w2, "w2 update")["ok"])

        push_fail = plugin.action_push({"target_library": w2})
        self.assertFalse(push_fail["ok"])
        self.assertEqual(push_fail["code"], "rejected_non_ff")

        fetched = plugin.action_fetch({"target_library": w2})
        self.assertTrue(fetched["ok"], fetched)
        self.assertEqual(fetched["ahead"], 1)
        self.assertEqual(fetched["behind"], 1)

        merged = plugin.action_merge({"target_library": w2, "op": "start", "ref": "origin/main"})
        self.assertFalse(merged["ok"])
        self.assertEqual(merged["code"], "conflict")
        self.assertIn("part.txt", merged["conflict_files"])
        self.assertTrue(merged["in_merge"])

        st_conflict = plugin.do_status(w2)
        self.assertTrue(st_conflict["in_merge"])
        self.assertIn("part.txt", st_conflict["conflict_files"])

        aborted = plugin.action_merge({"target_library": w2, "op": "abort"})
        self.assertTrue(aborted["ok"], aborted)
        st_clean = plugin.do_status(w2)
        self.assertFalse(st_clean["in_merge"])
        self.assertEqual(st_clean["conflict_files"], [])

        rebased = plugin.action_rebase({"target_library": w2, "op": "start", "onto": "origin/main"})
        self.assertFalse(rebased["ok"])
        self.assertEqual(rebased["code"], "conflict")
        self.assertTrue(rebased["in_rebase"])
        reb_abort = plugin.action_rebase({"target_library": w2, "op": "abort"})
        self.assertTrue(reb_abort["ok"], reb_abort)
        self.assertFalse(plugin.do_status(w2)["in_rebase"])

    def test_pull_request_url_construction(self):
        gh = git_ops.parse_remote_repo_url("git@" + "github.invalid:org/repo-lib.git")
        self.assertEqual(gh["owner"], "org")
        self.assertEqual(gh["repo"], "repo-lib")
        gh_url = git_ops.build_pr_url(gh, "github", "main", "feat/usb", title="Add USB")
        self.assertTrue(gh_url.endswith("/org/repo-lib/compare/main...feat%2Fusb?expand=1&title=Add%20USB"), gh_url)

        gl = git_ops.parse_remote_repo_url("https" + "://gitlab.invalid/team/sub/lib.git")
        self.assertEqual(git_ops.detect_pr_provider(gl["host"]), "gitlab")
        gl_url = git_ops.build_pr_url(gl, "gitlab", "main", "dev")
        self.assertIn("/-/merge_requests/new?", gl_url)

        gt = git_ops.parse_remote_repo_url("https" + "://gitea.invalid/alice/parts.git")
        self.assertEqual(git_ops.detect_pr_provider(gt["host"]), "gitea")
        gt_url = git_ops.build_pr_url(gt, "gitea", "main", "patch-1")
        self.assertTrue(gt_url.endswith("/alice/parts/compare/main...patch-1"), gt_url)

        custom_url = git_ops.build_pr_url(
            gh, "custom", "main", "dev",
            custom_template="https" + "://git.internal/{owner}/{repo}/pr/new?from={head}&to={base}",
        )
        self.assertTrue(custom_url.endswith("/org/repo-lib/pr/new?from=dev&to=main"), custom_url)


if __name__ == "__main__":
    unittest.main()
