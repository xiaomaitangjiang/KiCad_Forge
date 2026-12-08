import os
import pathlib
import unittest

from git_fixture import GitFixture
import plugin


class GraphicDiffTest(unittest.TestCase):
    def setUp(self):
        self.repo = GitFixture()
        self.addCleanup(self.repo.close)
        self.path = "封装.pretty/[Demo].kicad_mod"
        self.old = '(footprint "Demo" (fp_line (start 0 0) (end 1 0)))'
        self.current = self.old.replace("end 1", "end 2")
        self.base = self.repo.commit("base", {self.path: self.old})
        self.args = {"target_library": self.repo.path, "scope": "worktree"}

    def source(self, listing):
        return plugin.action_item_source({
            "target_library": self.repo.path,
            "comparison": listing["comparison"],
            **listing["items"][0],
        })

    def test_worktree_uses_real_disk_and_rejects_stale_source(self):
        self.repo.run("update-index", "--assume-unchanged", "--", self.path)
        self.repo.write(self.path, self.current)
        index = pathlib.Path(self.repo.path, ".git", "index")
        original_index = index.read_bytes()
        listing = plugin.action_changed_items(self.args)
        self.assertTrue(listing["ok"], listing)
        self.assertEqual(listing["items"][0]["file"]["path"], self.path)
        self.assertEqual(index.read_bytes(), original_index)
        source = self.source(listing)
        self.assertEqual(source["before_content"], self.old)
        self.assertEqual(source["after_content"], self.current)
        self.repo.write(self.path, self.old)
        self.assertEqual(self.source(listing)["code"], "stale_source")

    def test_index_only_delete_does_not_report_unchanged_disk_file(self):
        self.repo.run("rm", "--cached", "--", self.path)
        self.assertEqual(plugin.action_changed_items(self.args)["items"], [])

    def test_rename_paths_remain_literal_and_history_reads_snapshots(self):
        renamed = "封装.pretty/中文 [New].kicad_mod"
        self.repo.run("mv", "--", self.path, renamed)
        self.assertEqual(plugin.do_status(self.repo.path)["files"][0]["path"], renamed)
        oid = self.repo.commit("rename")
        items = plugin.action_changed_items({**self.args, "scope": "commit", "oid": oid})
        self.assertTrue(items["ok"], items)
        self.assertEqual(items["items"][0]["status"], "R")
        self.assertEqual(items["items"][0]["file"]["old_path"], self.path)
        self.assertEqual(self.source(items)["after_content"], self.old)

    def test_untracked_file_patch_and_path_validation(self):
        new = "demo.kicad_mod"
        self.repo.write(new, self.current + "\n")
        listing = plugin.action_changed_items(self.args)
        file = listing["items"][0]["file"]
        patch = plugin.action_diff({**self.args, "format": "file_patch_v1",
                                    "comparison": listing["comparison"], "file": file})
        self.assertTrue(patch["ok"], patch)
        self.assertIn('+(footprint "Demo"', patch["patch"])
        bogus = plugin.action_item_source({**self.args, **listing["items"][0],
            "comparison": listing["comparison"], "file": {**file, "path": "../outside.kicad_mod"}})
        self.assertEqual(bogus["code"], "invalid_request")
