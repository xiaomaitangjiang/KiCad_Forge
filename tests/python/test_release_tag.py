"""Exercise the same Git ref preflight used by the two workflows."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
GIT = shutil.which("git")
BASH = (Path(GIT).resolve().parents[1] / "bin/bash.exe"
        if os.name == "nt" and GIT else shutil.which("bash"))


@unittest.skipUnless(GIT and BASH and Path(BASH).is_file(), "Git and Bash required")
class ReleaseTagTests(unittest.TestCase):
    def test_absent_existing_and_inaccessible_remote(self):
        with tempfile.TemporaryDirectory() as directory:
            repo = Path(directory) / "repo"
            subprocess.run(["git", "init", "-q", repo], check=True)

            def git(*args):
                subprocess.run(["git", *args], cwd=repo, check=True)

            def preflight():
                return subprocess.run(
                    [BASH, (ROOT / "scripts/check_release_tag.sh").as_posix(), "v1.2.0"],
                    cwd=repo, capture_output=True).returncode

            git("remote", "add", "origin", ".")
            self.assertEqual(preflight(), 0)
            git("-c", "user.name=CI", "-c", "user.email=ci@example.com",
                "commit", "-q", "--allow-empty", "-m", "test")
            git("tag", "v1.2.0")
            self.assertEqual(preflight(), 1)
            git("remote", "set-url", "origin", str(repo / "missing"))
            self.assertNotIn(preflight(), (0, 1))
