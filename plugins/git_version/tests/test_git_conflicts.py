"""Tests for Git AST-backed symbol conflict inspection, preview sources, and resolution."""
import http.server
import json
import os
import pathlib
import re
import socketserver
import subprocess
import sys
import tempfile
import threading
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


def _extract_top_symbols(text):
    """Minimal S-expr top-level symbol extractor mimicking C++ symbol_lib_merge for Python tests."""
    if text is None:
        return [], {}
    stripped = text.strip()
    if not stripped.startswith("(kicad_symbol_lib"):
        raise plugin.GitFailure("parse_error", "Expected kicad_symbol_lib")

    # Verify balanced parens cleanly while extracting top-level forms inside (kicad_symbol_lib ...)
    i = len("(kicad_symbol_lib")
    n = len(stripped)
    headers = []
    symbols = {}
    order = []

    def skip_ws_and_comments(pos):
        while pos < n:
            if stripped[pos].isspace():
                pos += 1
            elif stripped[pos] == ";":
                nl = stripped.find("\n", pos)
                pos = n if nl == -1 else nl + 1
            else:
                break
        return pos

    def read_form(pos):
        in_str = False
        esc = False
        depth = 0
        start = pos
        while pos < n:
            ch = stripped[pos]
            if in_str:
                if esc:
                    esc = False
                elif ch == "\\":
                    esc = True
                elif ch == '"':
                    in_str = False
            else:
                if ch == '"':
                    in_str = True
                elif ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                    if depth == 0:
                        return stripped[start : pos + 1], pos + 1
            pos += 1
        raise plugin.GitFailure("parse_error", "Unterminated S-expression")

    while True:
        i = skip_ws_and_comments(i)
        if i >= n:
            raise plugin.GitFailure("parse_error", "Missing closing parenthesis")
        if stripped[i] == ")":
            break
        if stripped[i] != "(":
            raise plugin.GitFailure("parse_error", "Unexpected token in library")
        form, i = read_form(i)
        m = re.match(r'^\(\s*symbol\s+"([^"]+)"', form)
        if m:
            name = m.group(1)
            symbols[name] = form
            order.append(name)
        else:
            headers.append(form)
    return headers, symbols, order


def _fake_merge_symbol_lib(base_content, ours_content, theirs_content, resolutions=None):
    """Deterministic Python model matching POST /api/graphics/merge/symbol-lib contract."""
    if ours_content is None and theirs_content is None:
        raise plugin.GitFailure("invalid_request", "Missing both ours and theirs")

    b_hdr, b_syms, b_ord = ([], {}, []) if base_content is None else _extract_top_symbols(base_content)
    o_hdr, o_syms, o_ord = ([], {}, []) if ours_content is None else _extract_top_symbols(ours_content)
    t_hdr, t_syms, t_ord = ([], {}, []) if theirs_content is None else _extract_top_symbols(theirs_content)

    res_map = {}
    if isinstance(resolutions, list):
        for entry in resolutions:
            res_map[entry["name"]] = entry["choice"]
    elif isinstance(resolutions, dict):
        res_map = dict(resolutions)

    seen = []
    for name in o_ord + t_ord + b_ord:
        if name not in seen:
            seen.append(name)

    conflicts = []
    auto_merged = 0
    chosen_forms = []

    def _preview(hdrs, form):
        if form is None:
            return None
        parts = ["(kicad_symbol_lib", *hdrs, form, ")"]
        return "\n".join(parts)

    def _canon(s):
        return None if s is None else re.sub(r"\s+", " ", s.strip())

    for name in seen:
        b = b_syms.get(name)
        o = o_syms.get(name)
        t = t_syms.get(name)
        bc, oc, tc = _canon(b), _canon(o), _canon(t)

        pick = None
        ckind = None
        if oc == tc:
            pick = o
        elif bc == oc:
            pick = t
            auto_merged += 1
        elif bc == tc:
            pick = o
        else:
            if bc is None and oc is not None and tc is not None:
                ckind = "both_added"
            elif oc is None or tc is None:
                ckind = "modify_delete"
            else:
                ckind = "both_modified"

        if ckind is not None:
            choice = res_map.get(name)
            if choice == "ours":
                pick = o
            elif choice == "theirs":
                pick = t
            else:
                conflicts.append({
                    "name": name,
                    "kind": ckind,
                    "ours_source": _preview(o_hdr, o),
                    "theirs_source": _preview(t_hdr, t),
                })
                continue

        if pick is not None:
            chosen_forms.append(pick)

    merged_content = None
    if not conflicts:
        hdr = o_hdr or t_hdr or b_hdr
        merged_content = "\n".join(["(kicad_symbol_lib", *hdr, *chosen_forms, ")"]) + "\n"

    return {
        "ok": True,
        "merged_content": merged_content,
        "auto_merged_count": auto_merged,
        "conflicts": conflicts,
    }


def _sym_lib(symbols):
    blocks = "\n".join(
        f'  (symbol "{name}" (property "Value" "{val}" (at 0 0 0)))'
        for name, val in symbols
    )
    return f'(kicad_symbol_lib\n  (version 20231120)\n  (generator kicad_symbol_editor)\n{blocks}\n)\n'


class GitConflictTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="kf_git_conflict_")
        self.root = self.tmp.name
        self.bare = os.path.join(self.root, "remote.git")
        subprocess.run(
            [plugin.GIT_EXECUTABLE, "init", "--bare", "-b", "main", self.bare],
            check=True, capture_output=True, text=True,
        )
        self.bare_url = _file_url(self.bare)
        self.orig_manifest = plugin._api_manifest
        self.orig_merge_fn = plugin._merge_symbol_lib
        self.manifest_calls = []

        def fake_manifest(repo_root, target_lib):
            self.manifest_calls.append((repo_root, target_lib))
            return {
                "schema_version": "1.0",
                "derived": True,
                "root": os.path.basename(repo_root),
            }, ""

        plugin._api_manifest = fake_manifest
        plugin._merge_symbol_lib = _fake_merge_symbol_lib

    def tearDown(self):
        plugin._api_manifest = self.orig_manifest
        plugin._merge_symbol_lib = self.orig_merge_fn
        self.tmp.cleanup()

    def _setup_two_repos(self, sym_content, extra_files=None):
        repo_a = os.path.join(self.root, "repo_a")
        os.makedirs(repo_a, exist_ok=True)
        with open(os.path.join(repo_a, "parts.kicad_sym"), "w", encoding="utf-8", newline="\n") as f:
            f.write(sym_content)
        for rel, content in (extra_files or {}).items():
            full = os.path.join(repo_a, *rel.split("/"))
            os.makedirs(os.path.dirname(full), exist_ok=True)
            mode = "wb" if isinstance(content, bytes) else "w"
            kwargs = {} if isinstance(content, bytes) else {"encoding": "utf-8", "newline": "\n"}
            with open(full, mode, **kwargs) as f:
                f.write(content)

        res = plugin.do_init(repo_a, initial_branch="main", remote_url=self.bare_url)
        self.assertTrue(res["ok"], res)
        _configure_user(repo_a)
        if not res.get("committed"):
            c = plugin.do_commit(repo_a, "base")
            self.assertTrue(c["ok"], c)
        push_a = plugin.action_push({"target_library": repo_a, "set_upstream": True})
        self.assertTrue(push_a["ok"], push_a)

        repo_b = os.path.join(self.root, "repo_b")
        cl = plugin.action_clone({"url": self.bare_url, "destination": repo_b})
        self.assertTrue(cl["ok"], cl)
        _configure_user(repo_b)
        return repo_a, repo_b

    def test_auto_merges_disjoint_symbols_in_same_kicad_sym_during_pull(self):
        base = _sym_lib([("R1", "10k"), ("C1", "100n")])
        repo_a, repo_b = self._setup_two_repos(base)

        # Repo B edits C1 and pushes
        with open(os.path.join(repo_b, "parts.kicad_sym"), "w", encoding="utf-8", newline="\n") as f:
            f.write(_sym_lib([("R1", "10k"), ("C1", "220n")]))
        self.assertTrue(plugin.do_commit(repo_b, "update C1")["ok"])
        self.assertTrue(plugin.action_push({"target_library": repo_b})["ok"])

        # Repo A edits R1 (same file, adjacent lines so git text merge conflicts!)
        with open(os.path.join(repo_a, "parts.kicad_sym"), "w", encoding="utf-8", newline="\n") as f:
            f.write(_sym_lib([("R1", "4.7k"), ("C1", "100n")]))
        self.assertTrue(plugin.do_commit(repo_a, "update R1")["ok"])

        pull_res = plugin.action_pull({"target_library": repo_a, "strategy": "merge"})
        self.assertTrue(pull_res["ok"], pull_res)

        with open(os.path.join(repo_a, "parts.kicad_sym"), encoding="utf-8") as f:
            merged = f.read()
        self.assertIn('"R1" (property "Value" "4.7k"', merged)
        self.assertIn('"C1" (property "Value" "220n"', merged)

        st = plugin.do_status(repo_a)
        self.assertFalse(st["in_merge"])
        self.assertEqual(st["conflict_files"], [])

    def test_symbol_conflict_inspect_source_partial_and_final_resolve(self):
        base = _sym_lib([("R1", "10k"), ("U1", "LM358"), ("D1", "1N4148")])
        repo_a, repo_b = self._setup_two_repos(base)

        # Remote (B): updates R1 -> 22k, updates U1 -> NE555, adds L1 -> 10uH, updates D1 -> BAV99
        with open(os.path.join(repo_b, "parts.kicad_sym"), "w", encoding="utf-8", newline="\n") as f:
            f.write(_sym_lib([("R1", "22k"), ("U1", "NE555"), ("D1", "BAV99"), ("L1", "10uH")]))
        self.assertTrue(plugin.do_commit(repo_b, "remote changes")["ok"])
        self.assertTrue(plugin.action_push({"target_library": repo_b})["ok"])

        # Local (A): updates R1 -> 47k (conflict!), updates U1 -> TL072 (conflict!), keeps D1 untouched (auto-merge to BAV99)
        with open(os.path.join(repo_a, "parts.kicad_sym"), "w", encoding="utf-8", newline="\n") as f:
            f.write(_sym_lib([("R1", "47k"), ("U1", "TL072"), ("D1", "1N4148")]))
        self.assertTrue(plugin.do_commit(repo_a, "local changes")["ok"])

        # Force conflict markers in .kforge/manifest.json too if modified independently:
        pull_res = plugin.action_pull({"target_library": repo_a, "strategy": "merge"})
        self.assertFalse(pull_res["ok"])
        self.assertEqual(pull_res["code"], "conflict")
        self.assertTrue(pull_res["in_merge"])

        # Inspect conflict items
        items_res = plugin.action_conflict_items({"target_library": repo_a})
        self.assertTrue(items_res["ok"], items_res)
        self.assertTrue(items_res["in_merge"])
        items = items_res["items"]
        names = [item["name"] for item in items]
        self.assertEqual(names, ["R1", "U1"])
        self.assertEqual(items[0]["kind"], "symbol")
        self.assertEqual(items[0]["library"], "parts")
        self.assertEqual(items[0]["conflict_kind"], "both_modified")
        self.assertIsNone(items[0]["chosen"])
        self.assertNotIn(plugin.MANIFEST_PATH, [it["path"] for it in items])

        # Fetch preview source for R1
        src_r1 = plugin.action_conflict_source({"target_library": repo_a, "id": items[0]["id"]})
        self.assertTrue(src_r1["ok"], src_r1)
        self.assertIn('(symbol "R1"', src_r1["ours_content"])
        self.assertIn('"47k"', src_r1["ours_content"])
        self.assertNotIn('(symbol "U1"', src_r1["ours_content"])
        self.assertIn('(symbol "R1"', src_r1["theirs_content"])
        self.assertIn('"22k"', src_r1["theirs_content"])

        # Step 1: resolve only R1 = ours -> remains in conflict, pending state saved
        partial = plugin.action_resolve_conflict({
            "target_library": repo_a,
            "resolutions": [{"id": items[0]["id"], "choice": "ours"}],
        })
        self.assertTrue(partial["ok"], partial)
        self.assertFalse(partial["all_resolved"])
        items_mid = plugin.action_conflict_items({"target_library": repo_a})
        chosen_map = {it["name"]: it["chosen"] for it in items_mid["items"]}
        self.assertEqual(chosen_map, {"R1": "ours", "U1": None})

        # Step 2: resolve U1 = theirs -> writes merged file, auto-merges D1 & L1, refreshes manifest
        final_res = plugin.action_resolve_conflict({
            "target_library": repo_a,
            "resolutions": [{"id": items[1]["id"], "choice": "theirs"}],
        })
        self.assertTrue(final_res["ok"], final_res)
        self.assertTrue(final_res["all_resolved"], final_res)
        self.assertEqual(final_res["remaining_files"], [])
        self.assertFalse(os.path.exists(git_ops._choices_state_path(plugin.GIT_EXECUTABLE, repo_a)))

        with open(os.path.join(repo_a, "parts.kicad_sym"), encoding="utf-8") as f:
            merged_sym = f.read()
        self.assertIn('"R1" (property "Value" "47k"', merged_sym)
        self.assertIn('"U1" (property "Value" "NE555"', merged_sym)
        self.assertIn('"D1" (property "Value" "BAV99"', merged_sym)
        self.assertIn('"L1" (property "Value" "10uH"', merged_sym)

        # Continue merge commit & verify clean state
        cont = plugin.action_merge({"target_library": repo_a, "op": "continue"})
        self.assertTrue(cont["ok"], cont)
        st = plugin.do_status(repo_a)
        self.assertFalse(st["in_merge"])
        self.assertEqual(st["conflict_files"], [])

    def test_footprint_text_binary_choice_all_and_path_safety(self):
        fp_base = "(footprint \"SOIC-8\" (layer \"F.Cu\") (fp_text value \"BASE\"))\n"
        fp_ours = "(footprint \"SOIC-8\" (layer \"F.Cu\") (fp_text value \"OURS\"))\n"
        fp_theirs = "(footprint \"SOIC-8\" (layer \"F.Cu\") (fp_text value \"THEIRS\"))\n"
        repo_a, repo_b = self._setup_two_repos(
            _sym_lib([("R1", "10k")]),
            extra_files={
                "pkg.pretty/SOIC-8.kicad_mod": fp_base,
                "notes.md": "base line\n",
                "blob.bin": b"\x00\x01\x02",
            },
        )

        # Remote changes
        with open(os.path.join(repo_b, "pkg.pretty", "SOIC-8.kicad_mod"), "w", encoding="utf-8") as f:
            f.write(fp_theirs)
        with open(os.path.join(repo_b, "notes.md"), "w", encoding="utf-8") as f:
            f.write("theirs line\n")
        with open(os.path.join(repo_b, "blob.bin"), "wb") as f:
            f.write(b"\x00\x01\x99")
        self.assertTrue(plugin.do_commit(repo_b, "remote fp+text")["ok"])
        self.assertTrue(plugin.action_push({"target_library": repo_b})["ok"])

        # Local conflicting changes
        with open(os.path.join(repo_a, "pkg.pretty", "SOIC-8.kicad_mod"), "w", encoding="utf-8") as f:
            f.write(fp_ours)
        with open(os.path.join(repo_a, "notes.md"), "w", encoding="utf-8") as f:
            f.write("ours line\n")
        with open(os.path.join(repo_a, "blob.bin"), "wb") as f:
            f.write(b"\x00\x01\x77")
        self.assertTrue(plugin.do_commit(repo_a, "local fp+text")["ok"])

        pull_res = plugin.action_pull({"target_library": repo_a, "strategy": "merge"})
        self.assertFalse(pull_res["ok"])
        self.assertEqual(pull_res["code"], "conflict")

        items_res = plugin.action_conflict_items({"target_library": repo_a})
        self.assertTrue(items_res["ok"])
        by_path = {it["path"]: it for it in items_res["items"]}
        self.assertEqual(by_path["pkg.pretty/SOIC-8.kicad_mod"]["kind"], "footprint")
        self.assertEqual(by_path["pkg.pretty/SOIC-8.kicad_mod"]["library"], "pkg")
        self.assertEqual(by_path["notes.md"]["kind"], "text")
        self.assertEqual(by_path["blob.bin"]["kind"], "text")

        fp_src = plugin.action_conflict_source({"target_library": repo_a, "id": by_path["pkg.pretty/SOIC-8.kicad_mod"]["id"]})
        self.assertTrue(fp_src["ok"], fp_src)
        self.assertEqual(fp_src["ours_content"], fp_ours)
        self.assertEqual(fp_src["theirs_content"], fp_theirs)

        txt_src = plugin.action_conflict_source({"target_library": repo_a, "id": by_path["notes.md"]["id"]})
        self.assertTrue(txt_src["ok"], txt_src)
        self.assertFalse(txt_src["binary"])
        self.assertIn("-ours line", txt_src["diff_text"])
        self.assertIn("+theirs line", txt_src["diff_text"])

        bin_src = plugin.action_conflict_source({"target_library": repo_a, "id": by_path["blob.bin"]["id"]})
        self.assertTrue(bin_src["ok"], bin_src)
        self.assertTrue(bin_src["binary"])

        # Path traversal attempt must fail cleanly
        bad_src = plugin.action_conflict_source({
            "target_library": repo_a,
            "kind": "text",
            "path": "../escape.txt",
            "name": "escape",
        })
        self.assertFalse(bad_src["ok"])
        self.assertEqual(bad_src["code"], "invalid_request")

        # choice_all = theirs resolves all items at once
        all_res = plugin.action_resolve_conflict({"target_library": repo_a, "choice_all": "theirs"})
        self.assertTrue(all_res["ok"], all_res)
        self.assertTrue(all_res["all_resolved"], all_res)

        with open(os.path.join(repo_a, "pkg.pretty", "SOIC-8.kicad_mod"), encoding="utf-8") as f:
            self.assertEqual(f.read(), fp_theirs)
        with open(os.path.join(repo_a, "notes.md"), encoding="utf-8") as f:
            self.assertEqual(f.read(), "theirs line\n")
        with open(os.path.join(repo_a, "blob.bin"), "rb") as f:
            self.assertEqual(f.read(), b"\x00\x01\x99")

    def test_corrupt_kicad_sym_falls_back_to_text_and_abort_clears_pending(self):
        base = _sym_lib([("R1", "10k"), ("U1", "LM358")])
        repo_a, repo_b = self._setup_two_repos(base)

        with open(os.path.join(repo_b, "parts.kicad_sym"), "w", encoding="utf-8") as f:
            f.write("(kicad_symbol_lib UNCLOSED BROKEN")
        self.assertTrue(plugin.do_commit(repo_b, "corrupt sym")["ok"])
        self.assertTrue(plugin.action_push({"target_library": repo_b})["ok"])

        with open(os.path.join(repo_a, "parts.kicad_sym"), "w", encoding="utf-8") as f:
            f.write(_sym_lib([("R1", "99k"), ("U1", "LM358")]))
        self.assertTrue(plugin.do_commit(repo_a, "local sym")["ok"])

        pull_res = plugin.action_pull({"target_library": repo_a, "strategy": "merge"})
        self.assertFalse(pull_res["ok"])
        self.assertEqual(pull_res["code"], "conflict")

        items_res = plugin.action_conflict_items({"target_library": repo_a})
        self.assertTrue(items_res["ok"], items_res)
        self.assertEqual(len(items_res["items"]), 1)
        self.assertEqual(items_res["items"][0]["kind"], "text")
        self.assertTrue(len(items_res["warnings"]) >= 1)

        # Abort should recover clean worktree
        ab = plugin.action_merge({"target_library": repo_a, "op": "abort"})
        self.assertTrue(ab["ok"], ab)
        st = plugin.do_status(repo_a)
        self.assertFalse(st["in_merge"])

    def test_whole_file_modify_delete_and_rebase_abort_clears_pending(self):
        base = _sym_lib([("R1", "10k"), ("C1", "100n")])
        repo_a, repo_b = self._setup_two_repos(base)

        # Remote (B): updates C1
        with open(os.path.join(repo_b, "parts.kicad_sym"), "w", encoding="utf-8") as f:
            f.write(_sym_lib([("R1", "10k"), ("C1", "470n")]))
        self.assertTrue(plugin.do_commit(repo_b, "remote edit C1")["ok"])
        self.assertTrue(plugin.action_push({"target_library": repo_b})["ok"])

        # Local (A): deletes parts.kicad_sym entirely while keeping README
        os.remove(os.path.join(repo_a, "parts.kicad_sym"))
        with open(os.path.join(repo_a, "README.txt"), "w", encoding="utf-8") as f:
            f.write("removed library\n")
        self.assertTrue(plugin.do_commit(repo_a, "local delete lib")["ok"])

        # Rebase onto origin/main -> modify_delete conflict
        self.assertTrue(plugin.action_fetch({"target_library": repo_a})["ok"])
        rb = plugin.action_rebase({"target_library": repo_a, "op": "start"})
        self.assertFalse(rb["ok"])
        self.assertEqual(rb["code"], "conflict")
        self.assertTrue(rb["in_rebase"])

        items_res = plugin.action_conflict_items({"target_library": repo_a})
        self.assertTrue(items_res["ok"])
        self.assertTrue(items_res["in_rebase"])
        self.assertTrue(len(items_res["items"]) >= 1)
        # Note: in rebase, stage 2 is upstream/theirs-before-our-commit depending on git rebase side;
        # either way whole-file deletion stage exists on only one side => modify_delete.
        self.assertTrue(any(it["conflict_kind"] == "modify_delete" for it in items_res["items"]))

        # Save one partial choice and verify rebase --abort deletes the state file
        first_id = items_res["items"][0]["id"]
        plugin.action_resolve_conflict({
            "target_library": repo_a,
            "resolutions": [{"id": first_id, "choice": "theirs"}],
        })
        rb_abort = plugin.action_rebase({"target_library": repo_a, "op": "abort"})
        self.assertTrue(rb_abort["ok"], rb_abort)
        self.assertFalse(os.path.exists(git_ops._choices_state_path(plugin.GIT_EXECUTABLE, repo_a)))

        # Now test real merge choosing deleted side removes file cleanly
        mg = plugin.action_merge({"target_library": repo_a, "op": "start", "ref": "origin/main"})
        self.assertFalse(mg["ok"])
        self.assertEqual(mg["code"], "conflict")
        all_del = plugin.action_resolve_conflict({"target_library": repo_a, "choice_all": "ours"})
        self.assertTrue(all_del["ok"], all_del)
        self.assertTrue(all_del["all_resolved"])
        self.assertFalse(os.path.exists(os.path.join(repo_a, "parts.kicad_sym")))

    def test_http_merge_symbol_lib_wrapper_and_error_forwarding(self):
        plugin._merge_symbol_lib = self.orig_merge_fn
        received = {}
        mode = {"fail": False}

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(length)
                received["path"] = self.path
                received["json"] = json.loads(body.decode("utf-8"))
                if mode["fail"]:
                    payload = json.dumps({
                        "ok": False,
                        "code": "parse_error",
                        "error": "syntax error",
                    }).encode("utf-8")
                    self.send_response(400)
                else:
                    payload = json.dumps({
                        "ok": True,
                        "merged_content": "(kicad_symbol_lib)\n",
                        "auto_merged_count": 1,
                        "conflicts": [],
                    }).encode("utf-8")
                    self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, format, *args):
                pass

        class ReusableServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
            daemon_threads = True

        srv = ReusableServer(("127.0.0.1", 0), Handler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        old_url = os.environ.get("KFORGE_API_URL")
        try:
            port = srv.server_address[1]
            os.environ["KFORGE_API_URL"] = f"http://127.0.0.1:{port}"
            res = plugin._merge_symbol_lib("(kicad_symbol_lib)", "(kicad_symbol_lib)", "(kicad_symbol_lib)", {"R1": "ours"})
            self.assertTrue(res["ok"])
            self.assertEqual(res["auto_merged_count"], 1)
            self.assertEqual(received["path"], "/api/graphics/merge/symbol-lib")
            self.assertEqual(received["json"]["resolutions"], {"R1": "ours"})

            mode["fail"] = True
            with self.assertRaises(plugin.GitFailure) as ctx:
                plugin._merge_symbol_lib("bad", "bad", "bad")
            self.assertEqual(ctx.exception.code, "parse_error")
        finally:
            if old_url is None:
                os.environ.pop("KFORGE_API_URL", None)
            else:
                os.environ["KFORGE_API_URL"] = old_url
            srv.shutdown()
            srv.server_close()


if __name__ == "__main__":
    unittest.main()
