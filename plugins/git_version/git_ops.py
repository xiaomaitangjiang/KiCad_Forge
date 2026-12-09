"""Remote, branch, clone, merge, rebase, conflict resolution, and Pull Request operations for git_version."""
import difflib
import json
import ntpath
import os
import re
import shutil
import subprocess
import tempfile
import urllib.parse

LOCAL_TIMEOUT = 30
NETWORK_TIMEOUT = 120

_ALLOWED_URL_PREFIXES = ("https://", "http://", "ssh://", "git@", "file://")
_SAFE_REMOTE_NAME = re.compile(r"^[A-Za-z0-9._][A-Za-z0-9._/-]{0,63}$")


def git_env(extra=None):
    """Build non-interactive Git environment so subprocesses never block on TTY prompts."""
    env = os.environ.copy()
    env["GIT_TERMINAL_PROMPT"] = "0"
    env.setdefault("GCM_INTERACTIVE", "never")
    if extra:
        env.update(extra)
    return env


def validate_remote_url(url):
    """Allow only safe explicit Git remote URL schemes; reject option injection."""
    if not isinstance(url, str):
        return False, "远程仓库地址无效"
    cleaned = url.strip()
    if not cleaned or cleaned.startswith("-") or "\n" in cleaned or "\r" in cleaned or "\x00" in cleaned:
        return False, "远程仓库地址格式无效"
    lowered = cleaned.lower()
    if not any(lowered.startswith(prefix) for prefix in _ALLOWED_URL_PREFIXES):
        return False, "仅支持 https://、http://、ssh://、git@ 或 file:// 仓库地址"
    if lowered.startswith(("https://", "http://", "ssh://")):
        parsed = urllib.parse.urlparse(cleaned)
        if not parsed.netloc:
            return False, "远程仓库地址缺少主机名"
    elif lowered.startswith("git@"):
        if ":" not in cleaned[4:]:
            return False, "SSH 仓库地址格式无效"
    return True, cleaned


def validate_remote_name(name):
    if not isinstance(name, str):
        return False, "远程名称无效"
    cleaned = name.strip()
    if not cleaned or cleaned.startswith("-") or ".." in cleaned or not _SAFE_REMOTE_NAME.match(cleaned):
        return False, "远程名称包含非法字符"
    return True, cleaned


def validate_ref_arg(ref, label="引用"):
    if not isinstance(ref, str):
        return False, f"{label}无效"
    cleaned = ref.strip()
    if not cleaned or cleaned.startswith("-") or "\n" in cleaned or "\r" in cleaned or "\x00" in cleaned:
        return False, f"{label}格式无效"
    return True, cleaned


def run_git(git_executable, args, cwd=None, timeout=LOCAL_TIMEOUT, env_extra=None):
    """Execute git with non-interactive env and array arguments."""
    try:
        proc = subprocess.run(
            [git_executable, "-c", "core.quotepath=false"] + list(args),
            cwd=cwd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            env=git_env(env_extra),
        )
    except FileNotFoundError:
        return False, "", "未找到 Git 可执行文件", "git_unavailable"
    except subprocess.TimeoutExpired:
        return False, "", f"Git 操作超时（{timeout} 秒）", "timeout"
    except OSError as error:
        return False, "", str(error), "git_failed"
    stdout = proc.stdout.strip()
    stderr = proc.stderr.strip()
    if proc.returncode != 0:
        return False, stdout, stderr or stdout or f"git exited with {proc.returncode}", "git_failed"
    return True, stdout, stderr, ""


def git_dir_path(git_executable, root):
    ok, out, _, _ = run_git(git_executable, ["rev-parse", "--git-dir"], cwd=root)
    if not ok or not out:
        return os.path.join(root, ".git")
    return out if os.path.isabs(out) else os.path.normpath(os.path.join(root, out))


def repo_operation_state(git_executable, root):
    """Return (in_merge, in_rebase, conflict_files, unborn)."""
    gdir = git_dir_path(git_executable, root)
    in_merge = os.path.isfile(os.path.join(gdir, "MERGE_HEAD"))
    in_rebase = (
        os.path.isdir(os.path.join(gdir, "rebase-merge"))
        or os.path.isdir(os.path.join(gdir, "rebase-apply"))
    )
    conflicts = list_conflict_files(git_executable, root)
    ok_head, _, _, _ = run_git(git_executable, ["rev-parse", "--verify", "HEAD"], cwd=root)
    return in_merge, in_rebase, conflicts, (not ok_head)


def list_unmerged_stages(git_executable, root):
    """Return {path: {stage_int: oid}} from git ls-files -u -z."""
    try:
        proc = subprocess.run(
            [git_executable, "-c", "core.quotepath=false", "ls-files", "-u", "-z"],
            cwd=root,
            capture_output=True,
            timeout=LOCAL_TIMEOUT,
            env=git_env(),
        )
    except (OSError, subprocess.TimeoutExpired):
        return {}
    if proc.returncode != 0 or not proc.stdout:
        return {}
    stages = {}
    for entry in proc.stdout.split(b"\x00"):
        if not entry or b"\t" not in entry:
            continue
        meta, rel = entry.split(b"\t", 1)
        parts = meta.decode("ascii", "replace").split()
        if len(parts) < 3:
            continue
        oid = parts[1]
        try:
            stage = int(parts[2])
        except ValueError:
            continue
        path = rel.decode("utf-8", "replace")
        if path and stage in (1, 2, 3):
            stages.setdefault(path, {})[stage] = oid
    return dict(sorted(stages.items()))


def list_conflict_files(git_executable, root):
    """Return sorted list of unmerged paths from git ls-files -u -z."""
    return list(list_unmerged_stages(git_executable, root).keys())


def read_blob_bytes(git_executable, root, oid, limit=16 * 1024 * 1024):
    """Read raw object bytes from Git object store up to *limit* bytes."""
    if not oid:
        return None, False
    try:
        proc = subprocess.Popen(
            [git_executable, "cat-file", "blob", oid],
            cwd=root,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            env=git_env(),
        )
    except OSError:
        return None, False
    try:
        data = proc.stdout.read(limit + 1)
        truncated = len(data) > limit
        if truncated:
            data = data[:limit]
            try:
                proc.kill()
            except OSError:
                pass
        proc.wait(timeout=LOCAL_TIMEOUT)
    except subprocess.TimeoutExpired:
        try:
            proc.kill()
        except OSError:
            pass
        return None, False
    finally:
        try:
            proc.stdout.close()
        except OSError:
            pass
    if proc.returncode != 0 and not truncated:
        return None, False
    return data, truncated


def _choices_state_path(git_executable, root):
    return os.path.join(git_dir_path(git_executable, root), "kforge_conflict_choices.json")


def _load_pending_choices(git_executable, root):
    path = _choices_state_path(git_executable, root)
    if not os.path.isfile(path):
        return {}
    try:
        with open(path, encoding="utf-8") as handle:
            data = json.load(handle)
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def _save_pending_choices(git_executable, root, data):
    path = _choices_state_path(git_executable, root)
    if not data:
        clear_pending_choices(git_executable, root)
        return
    try:
        tmp = path + ".tmp"
        with open(tmp, "w", encoding="utf-8", newline="\n") as handle:
            json.dump(data, handle, ensure_ascii=False, sort_keys=True)
        os.replace(tmp, path)
    except OSError:
        pass


def clear_pending_choices(git_executable, root):
    path = _choices_state_path(git_executable, root)
    try:
        if os.path.isfile(path):
            os.remove(path)
    except OSError:
        pass


def _validate_repo_rel_path(root, rel_path):
    if (not isinstance(rel_path, str) or not rel_path or "\x00" in rel_path
            or "\\" in rel_path or ntpath.splitdrive(rel_path)[0]
            or any(part in ("", ".", "..") for part in rel_path.split("/"))):
        return False, "无效的仓库相对路径"
    real_root = os.path.realpath(root)
    joined = os.path.realpath(os.path.join(real_root, *rel_path.split("/")))
    try:
        common = os.path.commonpath([real_root, joined])
    except ValueError:
        common = ""
    if os.path.normcase(common) != os.path.normcase(real_root):
        return False, "文件路径超出仓库范围"
    return True, os.path.join(root, *rel_path.split("/"))


def _write_file_atomic(target_path, data_bytes):
    parent = os.path.dirname(target_path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    fd, tmp_path = tempfile.mkstemp(prefix=".kforge_merge_", dir=parent or ".")
    try:
        with os.fdopen(fd, "wb") as handle:
            handle.write(data_bytes)
        os.replace(tmp_path, target_path)
    except Exception:
        try:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)
        except OSError:
            pass
        raise


def _decode_symbol_bytes(data):
    if data is None:
        return None
    return data.decode("utf-8-sig")


def _conflict_kind_from_stages(stages):
    has_base = 1 in stages
    has_ours = 2 in stages
    has_theirs = 3 in stages
    if has_ours != has_theirs:
        return "modify_delete"
    if not has_base and has_ours and has_theirs:
        return "both_added"
    return "both_modified"


def _conflict_item_id(kind, path, name):
    return json.dumps([kind, path, name], ensure_ascii=False, separators=(",", ":"))


def _library_label(kind, path):
    filename = path.rsplit("/", 1)[-1].rsplit(".", 1)[0]
    if kind == "symbol":
        return filename
    if kind == "footprint":
        folder = path.rsplit("/", 1)[0] if "/" in path else ""
        parent = folder.rsplit("/", 1)[-1] if folder else ""
        return parent[:-7] if parent.lower().endswith(".pretty") else parent
    return ""


def list_remotes(git_executable, root):
    ok, out, _, _ = run_git(git_executable, ["remote", "-v"], cwd=root)
    if not ok or not out:
        return []
    seen = {}
    order = []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        name, url = parts[0], parts[1]
        kind = parts[2].strip("()") if len(parts) >= 3 else "fetch"
        if name not in seen:
            seen[name] = {"name": name, "url": url, "push_url": url}
            order.append(name)
        elif kind == "push":
            seen[name]["push_url"] = url
        else:
            seen[name]["url"] = url
    return [seen[name] for name in order]


def upstream_status(git_executable, root):
    """Return (upstream_ref, ahead_int, behind_int)."""
    ok_up, up, _, _ = run_git(
        git_executable,
        ["rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{upstream}"],
        cwd=root,
    )
    if not ok_up or not up:
        return "", 0, 0
    ok_cnt, counts, _, _ = run_git(
        git_executable,
        ["rev-list", "--left-right", "--count", "HEAD...@{upstream}"],
        cwd=root,
    )
    if not ok_cnt or not counts:
        return up, 0, 0
    parts = counts.split()
    try:
        ahead = int(parts[0]) if len(parts) >= 1 else 0
        behind = int(parts[1]) if len(parts) >= 2 else 0
    except ValueError:
        ahead, behind = 0, 0
    return up, ahead, behind


def is_directory_empty(path):
    if not os.path.exists(path):
        return True
    if not os.path.isdir(path):
        return False
    try:
        with os.scandir(path) as it:
            return next(it, None) is None
    except OSError:
        return False


def do_clone(git_executable, url, destination, branch=""):
    valid_url, url_or_err = validate_remote_url(url)
    if not valid_url:
        return {"ok": False, "code": "invalid_url", "error": url_or_err}
    if not isinstance(destination, str) or not destination.strip():
        return {"ok": False, "code": "invalid_destination", "error": "请指定克隆目标目录"}

    dest = os.path.abspath(destination.strip())
    if os.path.exists(dest):
        if not os.path.isdir(dest):
            return {"ok": False, "code": "destination_not_empty", "error": "目标路径已存在且不是目录"}
        if not is_directory_empty(dest):
            return {"ok": False, "code": "destination_not_empty", "error": "目标目录非空，请选择空目录以避免覆盖现有文件"}
    else:
        parent = os.path.dirname(dest)
        if parent and not os.path.isdir(parent):
            try:
                os.makedirs(parent, exist_ok=True)
            except OSError as error:
                return {"ok": False, "code": "io_error", "error": f"无法创建目标目录：{error}"}

    args = ["clone"]
    if isinstance(branch, str) and branch.strip():
        ok_b, branch_val = validate_ref_arg(branch, "分支名")
        if not ok_b:
            return {"ok": False, "code": "invalid_branch", "error": branch_val}
        args += ["--branch", branch_val]
    args += ["--", url_or_err, dest]

    ok, out, err, code = run_git(git_executable, args, timeout=NETWORK_TIMEOUT)
    if not ok:
        return {"ok": False, "code": code or "clone_failed", "error": err or "克隆仓库失败"}

    _, current_branch, _, _ = run_git(git_executable, ["rev-parse", "--abbrev-ref", "HEAD"], cwd=dest)
    return {
        "ok": True,
        "cloned": True,
        "destination": dest,
        "branch": current_branch or branch or "",
        "output": out or err or "克隆完成",
    }


def do_remote(git_executable, root, op="list", name="", url=""):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    op = (op or "list").strip().lower()
    if op == "list":
        return {"ok": True, "remotes": list_remotes(git_executable, root)}

    ok_n, clean_name = validate_remote_name(name)
    if not ok_n:
        return {"ok": False, "code": "invalid_remote", "error": clean_name}

    if op == "remove":
        ok, out, err, code = run_git(git_executable, ["remote", "remove", clean_name], cwd=root)
        if not ok:
            return {"ok": False, "code": code or "remote_failed", "error": err}
        return {"ok": True, "remotes": list_remotes(git_executable, root), "output": out}

    if op in ("add", "set_url"):
        ok_u, clean_url = validate_remote_url(url)
        if not ok_u:
            return {"ok": False, "code": "invalid_url", "error": clean_url}
        cmd = ["remote", "add", "--", clean_name, clean_url] if op == "add" else ["remote", "set-url", "--", clean_name, clean_url]
        ok, out, err, code = run_git(git_executable, cmd, cwd=root)
        if not ok:
            return {"ok": False, "code": code or "remote_failed", "error": err}
        return {"ok": True, "remotes": list_remotes(git_executable, root), "output": out}

    return {"ok": False, "code": "invalid_op", "error": f"不支持的远程操作：{op}"}


def do_branch(git_executable, root, op="list", name="", start_point="", checkout=True):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    op = (op or "list").strip().lower()

    def _list_branches():
        ok_cur, cur, _, _ = run_git(git_executable, ["rev-parse", "--abbrev-ref", "HEAD"], cwd=root)
        current = cur if ok_cur and cur != "HEAD" else ""
        ok_b, out, _, _ = run_git(
            git_executable,
            ["for-each-ref", "--format=%(refname:short)%09%(objectname)%09%(upstream:short)", "refs/heads"],
            cwd=root,
        )
        branches = []
        if ok_b and out:
            for line in out.splitlines():
                cols = line.split("\t")
                bname = cols[0] if len(cols) >= 1 else ""
                if not bname:
                    continue
                branches.append({
                    "name": bname,
                    "current": bname == current,
                    "head_oid": cols[1] if len(cols) >= 2 else "",
                    "upstream": cols[2] if len(cols) >= 3 else "",
                })
        return current, branches

    if op == "list":
        current, branches = _list_branches()
        return {"ok": True, "current": current, "branches": branches}

    ok_n, clean_name = validate_ref_arg(name, "分支名")
    if not ok_n:
        return {"ok": False, "code": "invalid_branch", "error": clean_name}
    ok_fmt, _, err_fmt, _ = run_git(git_executable, ["check-ref-format", "--branch", clean_name], cwd=root)
    if not ok_fmt:
        return {"ok": False, "code": "invalid_branch", "error": err_fmt or "分支名不合法"}

    if op == "create":
        args = ["checkout", "-b", clean_name] if checkout else ["branch", clean_name]
        if isinstance(start_point, str) and start_point.strip():
            ok_sp, sp = validate_ref_arg(start_point, "起点引用")
            if not ok_sp:
                return {"ok": False, "code": "invalid_ref", "error": sp}
            args.append(sp)
        ok, out, err, code = run_git(git_executable, args, cwd=root)
        if not ok:
            return {"ok": False, "code": code or "branch_failed", "error": err}
        current, branches = _list_branches()
        return {"ok": True, "current": current, "branches": branches, "output": out or err}

    if op == "checkout":
        ok, out, err, code = run_git(git_executable, ["checkout", clean_name], cwd=root)
        if not ok:
            return {"ok": False, "code": code or "checkout_failed", "error": err}
        current, branches = _list_branches()
        return {"ok": True, "current": current, "branches": branches, "output": out or err}

    return {"ok": False, "code": "invalid_op", "error": f"不支持的分支操作：{op}"}


def _try_auto_resolve_safe_conflicts(
    git_executable,
    root,
    lib_path,
    manifest_path,
    write_manifest_fn,
    mode,
    merge_symbol_lib_fn=None,
):
    """Auto-resolve zero-conflict .kicad_sym files via AST merge and derived .kforge/manifest.json."""
    stages_map = list_unmerged_stages(git_executable, root)
    norm_manifest = manifest_path.replace(os.sep, "/")

    if merge_symbol_lib_fn:
        for rel_path, stages in list(stages_map.items()):
            if not rel_path.lower().endswith(".kicad_sym"):
                continue
            ok_p, abs_path = _validate_repo_rel_path(root, rel_path)
            if not ok_p:
                continue
            try:
                base_b, base_trunc = read_blob_bytes(git_executable, root, stages.get(1, ""))
                ours_b, ours_trunc = read_blob_bytes(git_executable, root, stages.get(2, ""))
                theirs_b, theirs_trunc = read_blob_bytes(git_executable, root, stages.get(3, ""))
                if base_trunc or ours_trunc or theirs_trunc:
                    continue
                res = merge_symbol_lib_fn(
                    _decode_symbol_bytes(base_b),
                    _decode_symbol_bytes(ours_b),
                    _decode_symbol_bytes(theirs_b),
                    None,
                )
            except Exception:
                continue
            if isinstance(res, dict) and res.get("ok") and not res.get("conflicts") and res.get("merged_content") is not None:
                try:
                    _write_file_atomic(abs_path, res["merged_content"].encode("utf-8"))
                    run_git(git_executable, ["add", "--", rel_path], cwd=root)
                except OSError:
                    pass

    conflicts = list_conflict_files(git_executable, root)
    if any(c != norm_manifest for c in conflicts):
        return False, conflicts
    if write_manifest_fn:
        ok_m, _ = write_manifest_fn(root, lib_path)
        if not ok_m and norm_manifest in conflicts:
            run_git(git_executable, ["checkout", "--ours", "--", norm_manifest], cwd=root)
        if os.path.isfile(os.path.join(root, manifest_path)):
            run_git(git_executable, ["add", "--", norm_manifest], cwd=root)
    elif norm_manifest in conflicts:
        run_git(git_executable, ["checkout", "--ours", "--", norm_manifest], cwd=root)
        run_git(git_executable, ["add", "--", norm_manifest], cwd=root)
    if mode == "rebase":
        ok, _, _, _ = run_git(
            git_executable, ["-c", "core.editor=true", "rebase", "--continue"],
            cwd=root, env_extra={"GIT_EDITOR": "true"},
        )
    else:
        ok, _, _, _ = run_git(
            git_executable, ["commit", "--no-edit"],
            cwd=root, env_extra={"GIT_EDITOR": "true"},
        )
    remaining = list_conflict_files(git_executable, root)
    if ok and not remaining:
        clear_pending_choices(git_executable, root)
    return ok, remaining


def do_fetch(git_executable, root, remote="", prune=False):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    args = ["fetch"]
    if prune:
        args.append("--prune")
    if isinstance(remote, str) and remote.strip():
        ok_r, clean_remote = validate_remote_name(remote)
        if not ok_r:
            return {"ok": False, "code": "invalid_remote", "error": clean_remote}
        args.append(clean_remote)
    else:
        args.append("--all")
    ok, out, err, code = run_git(git_executable, args, cwd=root, timeout=NETWORK_TIMEOUT)
    if not ok:
        return {"ok": False, "code": code or "fetch_failed", "error": err}
    up, ahead, behind = upstream_status(git_executable, root)
    return {
        "ok": True,
        "output": out or err or "已检查远程更新",
        "upstream": up,
        "ahead": ahead,
        "behind": behind,
        "remotes": list_remotes(git_executable, root),
    }


def do_pull(git_executable, root, lib_path="", strategy="merge", remote="", branch="",
            manifest_path=".kforge/manifest.json", write_manifest_fn=None, merge_symbol_lib_fn=None):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    strategy = (strategy or "merge").strip().lower()
    if strategy not in ("merge", "rebase"):
        return {"ok": False, "code": "invalid_strategy", "error": f"不支持的拉取策略：{strategy}"}

    args = ["pull", "--no-edit"] if strategy == "merge" else ["pull"]
    args.append("--rebase" if strategy == "rebase" else "--no-rebase")
    if isinstance(remote, str) and remote.strip():
        ok_r, clean_remote = validate_remote_name(remote)
        if not ok_r:
            return {"ok": False, "code": "invalid_remote", "error": clean_remote}
        args.append(clean_remote)
        if isinstance(branch, str) and branch.strip():
            ok_b, clean_branch = validate_ref_arg(branch, "分支名")
            if not ok_b:
                return {"ok": False, "code": "invalid_branch", "error": clean_branch}
            args.append(clean_branch)

    ok, out, err, code = run_git(git_executable, args, cwd=root, timeout=NETWORK_TIMEOUT)
    if ok:
        up, ahead, behind = upstream_status(git_executable, root)
        return {
            "ok": True,
            "output": out or err or "同步完成",
            "upstream": up,
            "ahead": ahead,
            "behind": behind,
        }

    in_merge, in_rebase, conflicts, _ = repo_operation_state(git_executable, root)
    if conflicts:
        resolved, remaining = _try_auto_resolve_safe_conflicts(
            git_executable, root, lib_path, manifest_path, write_manifest_fn, strategy,
            merge_symbol_lib_fn=merge_symbol_lib_fn,
        )
        if resolved and not remaining:
            up, ahead, behind = upstream_status(git_executable, root)
            return {
                "ok": True,
                "output": "已自动同步",
                "upstream": up,
                "ahead": ahead,
                "behind": behind,
            }
        in_merge, in_rebase, remaining, _ = repo_operation_state(git_executable, root)
        return {
            "ok": False,
            "code": "conflict",
            "error": "存在冲突，需要选择保留的版本",
            "conflict_files": remaining,
            "in_merge": in_merge,
            "in_rebase": in_rebase,
        }

    return {"ok": False, "code": code or "pull_failed", "error": err or out or "拉取失败"}


def do_push(git_executable, root, remote="", branch="", set_upstream=False):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}

    remotes = list_remotes(git_executable, root)
    if not remotes:
        return {"ok": False, "code": "no_remote", "error": "尚未绑定远程仓库"}

    up, _, _ = upstream_status(git_executable, root)
    args = ["push"]
    if set_upstream or not up:
        args.append("-u")

    clean_remote = ""
    if isinstance(remote, str) and remote.strip():
        ok_r, clean_remote = validate_remote_name(remote)
        if not ok_r:
            return {"ok": False, "code": "invalid_remote", "error": clean_remote}
    elif not up:
        clean_remote = remotes[0]["name"]

    clean_branch = ""
    if isinstance(branch, str) and branch.strip():
        ok_b, clean_branch = validate_ref_arg(branch, "分支名")
        if not ok_b:
            return {"ok": False, "code": "invalid_branch", "error": clean_branch}
    elif not up:
        ok_cur, cur, _, _ = run_git(git_executable, ["rev-parse", "--abbrev-ref", "HEAD"], cwd=root)
        if ok_cur and cur and cur != "HEAD":
            clean_branch = cur

    if clean_remote:
        args.append(clean_remote)
        if clean_branch:
            args.append(clean_branch)

    ok, out, err, code = run_git(git_executable, args, cwd=root, timeout=NETWORK_TIMEOUT)
    if ok:
        up2, ahead, behind = upstream_status(git_executable, root)
        return {
            "ok": True,
            "output": out or err or "推送成功",
            "upstream": up2,
            "ahead": ahead,
            "behind": behind,
        }

    combined = f"{out}\n{err}".lower()
    if any(tok in combined for tok in ("non-fast-forward", "fetch first", "[rejected]", "updates were rejected")):
        return {
            "ok": False,
            "code": "rejected_non_ff",
            "error": "远程有更新提交，请先同步后再推送",
            "detail": err or out,
        }
    return {"ok": False, "code": code or "push_failed", "error": err or out or "推送失败"}


def do_merge(git_executable, root, lib_path="", op="start", ref="", message="",
             manifest_path=".kforge/manifest.json", write_manifest_fn=None, merge_symbol_lib_fn=None):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    op = (op or "start").strip().lower()

    if op == "abort":
        ok, out, err, code = run_git(git_executable, ["merge", "--abort"], cwd=root)
        if not ok:
            return {"ok": False, "code": code or "merge_abort_failed", "error": err}
        clear_pending_choices(git_executable, root)
        return {"ok": True, "aborted": True, "output": out or "已放弃合并"}

    if op == "continue":
        remaining = list_conflict_files(git_executable, root)
        if remaining:
            return {
                "ok": False,
                "code": "conflict",
                "error": "仍有未解决的冲突文件",
                "conflict_files": remaining,
                "in_merge": True,
            }
        if write_manifest_fn:
            write_manifest_fn(root, lib_path)
            norm_manifest = manifest_path.replace(os.sep, "/")
            if os.path.isfile(os.path.join(root, manifest_path)):
                run_git(git_executable, ["add", "--", norm_manifest], cwd=root)
        cmd = ["commit", "--no-edit"]
        if isinstance(message, str) and message.strip():
            cmd = ["commit", "-m", message.strip()]
        ok, out, err, code = run_git(git_executable, cmd, cwd=root, env_extra={"GIT_EDITOR": "true"})
        if not ok:
            return {"ok": False, "code": code or "merge_continue_failed", "error": err}
        return {"ok": True, "merged": True, "output": out or "合并完成"}

    if op == "start":
        target_ref = (ref or "").strip()
        if not target_ref:
            up, _, _ = upstream_status(git_executable, root)
            target_ref = up
        if not target_ref:
            return {"ok": False, "code": "no_upstream", "error": "当前分支尚未关联远程跟踪分支"}
        ok_r, clean_ref = validate_ref_arg(target_ref, "目标分支")
        if not ok_r:
            return {"ok": False, "code": "invalid_ref", "error": clean_ref}

        cmd = ["merge", "--no-edit"]
        if isinstance(message, str) and message.strip():
            cmd += ["-m", message.strip()]
        cmd.append(clean_ref)

        ok, out, err, code = run_git(git_executable, cmd, cwd=root, env_extra={"GIT_EDITOR": "true"})
        if ok:
            return {"ok": True, "merged": True, "output": out or err or "合并完成"}

        in_merge, in_rebase, conflicts, _ = repo_operation_state(git_executable, root)
        if conflicts:
            resolved, remaining = _try_auto_resolve_safe_conflicts(
                git_executable, root, lib_path, manifest_path, write_manifest_fn, "merge",
                merge_symbol_lib_fn=merge_symbol_lib_fn,
            )
            if resolved and not remaining:
                return {"ok": True, "merged": True, "output": "已自动完成合并"}
            in_merge, in_rebase, remaining, _ = repo_operation_state(git_executable, root)
            return {
                "ok": False,
                "code": "conflict",
                "error": "合并存在冲突，请选择保留的版本",
                "conflict_files": remaining,
                "in_merge": in_merge,
                "in_rebase": in_rebase,
            }
        return {"ok": False, "code": code or "merge_failed", "error": err or out or "合并失败"}

    return {"ok": False, "code": "invalid_op", "error": f"不支持的合并操作：{op}"}


def do_rebase(git_executable, root, lib_path="", op="start", onto="",
              manifest_path=".kforge/manifest.json", write_manifest_fn=None, merge_symbol_lib_fn=None):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    op = (op or "start").strip().lower()

    if op == "abort":
        ok, out, err, code = run_git(git_executable, ["rebase", "--abort"], cwd=root)
        if not ok:
            return {"ok": False, "code": code or "rebase_abort_failed", "error": err}
        clear_pending_choices(git_executable, root)
        return {"ok": True, "aborted": True, "output": out or "已放弃变基"}

    if op == "skip":
        ok, out, err, code = run_git(
            git_executable, ["rebase", "--skip"], cwd=root, env_extra={"GIT_EDITOR": "true"}
        )
        if not ok:
            in_merge, in_rebase, conflicts, _ = repo_operation_state(git_executable, root)
            if conflicts:
                return {
                    "ok": False, "code": "conflict", "error": "变基存在冲突",
                    "conflict_files": conflicts, "in_merge": in_merge, "in_rebase": in_rebase,
                }
            return {"ok": False, "code": code or "rebase_skip_failed", "error": err}
        return {"ok": True, "rebased": True, "output": out or "已跳过当前提交"}

    if op == "continue":
        remaining = list_conflict_files(git_executable, root)
        if remaining:
            return {
                "ok": False, "code": "conflict", "error": "仍有未解决的冲突文件",
                "conflict_files": remaining, "in_rebase": True,
            }
        if write_manifest_fn:
            write_manifest_fn(root, lib_path)
            norm_manifest = manifest_path.replace(os.sep, "/")
            if os.path.isfile(os.path.join(root, manifest_path)):
                run_git(git_executable, ["add", "--", norm_manifest], cwd=root)
        ok, out, err, code = run_git(
            git_executable, ["-c", "core.editor=true", "rebase", "--continue"],
            cwd=root, env_extra={"GIT_EDITOR": "true"},
        )
        if not ok:
            in_merge, in_rebase, conflicts, _ = repo_operation_state(git_executable, root)
            if conflicts:
                return {
                    "ok": False, "code": "conflict", "error": "下一提交仍有冲突",
                    "conflict_files": conflicts, "in_merge": in_merge, "in_rebase": in_rebase,
                }
            return {"ok": False, "code": code or "rebase_continue_failed", "error": err}
        return {"ok": True, "rebased": True, "output": out or "变基完成"}

    if op == "start":
        target = (onto or "").strip()
        if not target:
            up, _, _ = upstream_status(git_executable, root)
            target = up
        if not target:
            return {"ok": False, "code": "no_upstream", "error": "当前分支尚未关联远程跟踪分支"}
        ok_r, clean_onto = validate_ref_arg(target, "目标引用")
        if not ok_r:
            return {"ok": False, "code": "invalid_ref", "error": clean_onto}
        ok, out, err, code = run_git(
            git_executable, ["rebase", clean_onto], cwd=root, env_extra={"GIT_EDITOR": "true"}
        )
        if ok:
            return {"ok": True, "rebased": True, "output": out or err or "变基完成"}
        in_merge, in_rebase, conflicts, _ = repo_operation_state(git_executable, root)
        if conflicts:
            resolved, remaining = _try_auto_resolve_safe_conflicts(
                git_executable, root, lib_path, manifest_path, write_manifest_fn, "rebase",
                merge_symbol_lib_fn=merge_symbol_lib_fn,
            )
            if resolved and not remaining:
                return {"ok": True, "rebased": True, "output": "已自动完成变基"}
            in_merge, in_rebase, remaining, _ = repo_operation_state(git_executable, root)
            return {
                "ok": False, "code": "conflict", "error": "变基存在冲突",
                "conflict_files": remaining, "in_merge": in_merge, "in_rebase": in_rebase,
            }
        return {"ok": False, "code": code or "rebase_failed", "error": err or out or "变基失败"}

    return {"ok": False, "code": "invalid_op", "error": f"不支持的变基操作：{op}"}


def parse_remote_repo_url(url):
    """Parse HTTPS/SSH/git@ remote URL into (scheme_host, host, owner, repo)."""
    if not url:
        return None
    cleaned = url.strip()
    if cleaned.startswith("git@"):
        # git@github.com:owner/repo.git
        body = cleaned[4:]
        if ":" not in body:
            return None
        host, path = body.split(":", 1)
        scheme = "https"
    elif cleaned.startswith(("https://", "http://", "ssh://")):
        parsed = urllib.parse.urlparse(cleaned)
        host = parsed.hostname or ""
        path = (parsed.path or "").lstrip("/")
        scheme = "http" if parsed.scheme == "http" else "https"
    else:
        return None
    if not host or not path:
        return None
    if path.endswith(".git"):
        path = path[:-4]
    parts = [p for p in path.split("/") if p]
    if len(parts) < 2:
        return None
    repo = parts[-1]
    owner = "/".join(parts[:-1])
    return {
        "base_url": f"{scheme}://{host}/{owner}/{repo}",
        "host": host.lower(),
        "owner": owner,
        "repo": repo,
    }


def detect_pr_provider(host, preference="auto"):
    pref = (preference or "auto").strip().lower()
    if pref in ("github", "gitlab", "gitea", "custom"):
        return pref
    host_l = (host or "").lower()
    if "github" in host_l:
        return "github"
    if "gitlab" in host_l:
        return "gitlab"
    if "gitea" in host_l or "codeberg" in host_l or "forgejo" in host_l:
        return "gitea"
    return "github"


def build_pr_url(info, provider, base, head, title="", custom_template=""):
    base_enc = urllib.parse.quote(base or "main", safe="")
    head_enc = urllib.parse.quote(head or "", safe="")
    title_enc = urllib.parse.quote(title or "", safe="")
    if provider == "custom" and custom_template:
        return (
            custom_template
            .replace("{base}", base_enc)
            .replace("{head}", head_enc)
            .replace("{owner}", urllib.parse.quote(info["owner"], safe="/"))
            .replace("{repo}", urllib.parse.quote(info["repo"], safe=""))
            .replace("{title}", title_enc)
        )
    if provider == "gitlab":
        qs = urllib.parse.urlencode({
            "merge_request[source_branch]": head or "",
            "merge_request[target_branch]": base or "main",
            **({"merge_request[title]": title} if title else {}),
        })
        return f"{info['base_url']}/-/merge_requests/new?{qs}"
    if provider == "gitea":
        return f"{info['base_url']}/compare/{base_enc}...{head_enc}"
    # github default
    url = f"{info['base_url']}/compare/{base_enc}...{head_enc}?expand=1"
    if title:
        url += f"&title={title_enc}"
    return url


def _detect_pr_cli(provider, root):
    tool = "gh" if provider == "github" else ("glab" if provider == "gitlab" else "")
    if not tool or not shutil.which(tool):
        return False, ""
    try:
        proc = subprocess.run(
            [tool, "auth", "status"],
            cwd=root,
            capture_output=True,
            text=True,
            timeout=10,
            env=git_env(),
        )
        return proc.returncode == 0, tool
    except (OSError, subprocess.TimeoutExpired):
        return False, ""


def do_pull_request(git_executable, root, op="inspect", remote="", base="", head="",
                    title="", body="", provider="auto", custom_url_template=""):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    remotes = list_remotes(git_executable, root)
    if not remotes:
        return {"ok": False, "code": "no_remote", "error": "尚未绑定远程仓库"}

    chosen = None
    if remote:
        for item in remotes:
            if item["name"] == remote:
                chosen = item
                break
    if chosen is None:
        chosen = remotes[0]

    info = parse_remote_repo_url(chosen["url"])
    if info is None:
        return {"ok": False, "code": "unsupported_remote", "error": "当前远程仓库地址不支持生成 Pull Request 链接"}

    resolved_provider = detect_pr_provider(info["host"], provider)
    if not head:
        ok_cur, cur, _, _ = run_git(git_executable, ["rev-parse", "--abbrev-ref", "HEAD"], cwd=root)
        head = cur if ok_cur and cur != "HEAD" else ""
    if not base:
        ok_sym, sym, _, _ = run_git(
            git_executable, ["symbolic-ref", f"refs/remotes/{chosen['name']}/HEAD"], cwd=root
        )
        if ok_sym and sym:
            base = sym.rsplit("/", 1)[-1]
        else:
            ok_main, _, _, _ = run_git(
                git_executable, ["show-ref", "--verify", "--quiet", f"refs/remotes/{chosen['name']}/main"], cwd=root
            )
            ok_master, _, _, _ = run_git(
                git_executable, ["show-ref", "--verify", "--quiet", f"refs/remotes/{chosen['name']}/master"], cwd=root
            ) if not ok_main else (False, "", "", "")
            base = "main" if ok_main else ("master" if ok_master else "main")

    web_url = build_pr_url(info, resolved_provider, base, head, title=title, custom_template=custom_url_template)
    cli_ok, cli_tool = _detect_pr_cli(resolved_provider, root)

    op = (op or "inspect").strip().lower()
    if op == "inspect":
        return {
            "ok": True,
            "provider": resolved_provider,
            "remote": chosen["name"],
            "remote_url": chosen["url"],
            "base": base,
            "head": head,
            "url": web_url,
            "cli_available": cli_ok,
            "cli_tool": cli_tool,
        }

    if op == "create":
        if cli_ok and cli_tool == "gh":
            cmd = ["gh", "pr", "create", "--base", base, "--head", head]
            if title:
                cmd += ["--title", title]
            if body:
                cmd += ["--body", body]
            if not title:
                cmd.append("--fill")
            try:
                proc = subprocess.run(
                    cmd, cwd=root, capture_output=True, text=True,
                    encoding="utf-8", errors="replace", timeout=NETWORK_TIMEOUT, env=git_env(),
                )
                if proc.returncode == 0:
                    created_url = proc.stdout.strip().splitlines()[-1] if proc.stdout.strip() else web_url
                    return {"ok": True, "mode": "cli", "url": created_url, "output": proc.stdout.strip()}
            except (OSError, subprocess.TimeoutExpired):
                pass
        elif cli_ok and cli_tool == "glab":
            cmd = ["glab", "mr", "create", "--target-branch", base, "--source-branch", head, "--yes"]
            if title:
                cmd += ["--title", title]
            if body:
                cmd += ["--description", body]
            try:
                proc = subprocess.run(
                    cmd, cwd=root, capture_output=True, text=True,
                    encoding="utf-8", errors="replace", timeout=NETWORK_TIMEOUT, env=git_env(),
                )
                if proc.returncode == 0:
                    return {"ok": True, "mode": "cli", "url": web_url, "output": proc.stdout.strip()}
            except (OSError, subprocess.TimeoutExpired):
                pass

        return {
            "ok": True,
            "mode": "browser_url",
            "provider": resolved_provider,
            "url": web_url,
            "base": base,
            "head": head,
        }

    return {"ok": False, "code": "invalid_op", "error": f"不支持的 PR 操作：{op}"}


def _read_symbol_stages(git_executable, root, stages):
    base_b, b_trunc = read_blob_bytes(git_executable, root, stages.get(1, ""))
    ours_b, o_trunc = read_blob_bytes(git_executable, root, stages.get(2, ""))
    theirs_b, t_trunc = read_blob_bytes(git_executable, root, stages.get(3, ""))
    if b_trunc or o_trunc or t_trunc:
        return None, None, None, "payload_too_large"
    try:
        return (
            _decode_symbol_bytes(base_b),
            _decode_symbol_bytes(ours_b),
            _decode_symbol_bytes(theirs_b),
            "",
        )
    except UnicodeError:
        return None, None, None, "unicode_error"


def _is_fallback_merge_error(error):
    code = getattr(error, "code", "")
    return isinstance(error, (UnicodeError, ValueError)) or code in (
        "parse_error",
        "unsupported_format",
        "payload_too_large",
        "invalid_request",
    )


def do_conflict_items(
    git_executable,
    root,
    manifest_path=".kforge/manifest.json",
    merge_symbol_lib_fn=None,
):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}

    in_merge, in_rebase, _, _ = repo_operation_state(git_executable, root)
    stages_map = list_unmerged_stages(git_executable, root)
    pending = _load_pending_choices(git_executable, root)
    norm_manifest = manifest_path.replace(os.sep, "/")

    items = []
    auto_merged_files = []
    auto_resolved_ready = []
    warnings = []
    has_derived_manifest = False

    for rel_path, stages in stages_map.items():
        if rel_path == norm_manifest:
            has_derived_manifest = True
            continue
        ok_p, _ = _validate_repo_rel_path(root, rel_path)
        if not ok_p:
            warnings.append({"path": rel_path, "error": "路径超出仓库安全范围"})
            continue

        lower_path = rel_path.lower()
        if lower_path.endswith(".kicad_sym") and merge_symbol_lib_fn is not None:
            base_s, ours_s, theirs_s, read_err = _read_symbol_stages(git_executable, root, stages)
            if read_err:
                warnings.append({"path": rel_path, "code": read_err, "error": "符号库读取超限或编码无效，已按文本冲突处理"})
            else:
                try:
                    merge_res = merge_symbol_lib_fn(base_s, ours_s, theirs_s, None)
                    auto_cnt = int(merge_res.get("auto_merged_count") or 0)
                    sym_conflicts = merge_res.get("conflicts") or []
                    if auto_cnt > 0 or not sym_conflicts:
                        auto_merged_files.append({"path": rel_path, "auto_merged_count": auto_cnt})
                    if not sym_conflicts:
                        auto_resolved_ready.append(rel_path)
                        continue
                    file_pending = pending.get(rel_path, {}) if isinstance(pending.get(rel_path), dict) else {}
                    lib_label = _library_label("symbol", rel_path)
                    for conflict in sym_conflicts:
                        sym_name = conflict.get("name") or ""
                        items.append({
                            "id": _conflict_item_id("symbol", rel_path, sym_name),
                            "kind": "symbol",
                            "path": rel_path,
                            "name": sym_name,
                            "library": lib_label,
                            "conflict_kind": conflict.get("kind") or "both_modified",
                            "ours_exists": conflict.get("ours_source") is not None,
                            "theirs_exists": conflict.get("theirs_source") is not None,
                            "chosen": file_pending.get(sym_name),
                        })
                    continue
                except Exception as error:
                    if not _is_fallback_merge_error(error):
                        return {
                            "ok": False,
                            "code": getattr(error, "code", "graphics_unavailable"),
                            "error": str(error),
                        }
                    warnings.append({
                        "path": rel_path,
                        "code": getattr(error, "code", "parse_error"),
                        "error": str(error),
                    })

        if lower_path.endswith(".kicad_mod"):
            fp_name = rel_path.rsplit("/", 1)[-1].rsplit(".", 1)[0]
            items.append({
                "id": _conflict_item_id("footprint", rel_path, fp_name),
                "kind": "footprint",
                "path": rel_path,
                "name": fp_name,
                "library": _library_label("footprint", rel_path),
                "conflict_kind": _conflict_kind_from_stages(stages),
                "ours_exists": 2 in stages,
                "theirs_exists": 3 in stages,
                "chosen": None,
            })
        else:
            items.append({
                "id": _conflict_item_id("text", rel_path, rel_path),
                "kind": "text",
                "path": rel_path,
                "name": rel_path,
                "library": "",
                "conflict_kind": _conflict_kind_from_stages(stages),
                "ours_exists": 2 in stages,
                "theirs_exists": 3 in stages,
                "chosen": None,
            })

    return {
        "ok": True,
        "in_merge": in_merge,
        "in_rebase": in_rebase,
        "items": items,
        "auto_merged_files": auto_merged_files,
        "auto_resolved_ready": auto_resolved_ready,
        "has_derived_manifest": has_derived_manifest,
        "warnings": warnings,
    }


def _parse_conflict_target(args):
    item_id = args.get("id") or args.get("item_id")
    if isinstance(item_id, str) and item_id:
        try:
            decoded = json.loads(item_id)
            if isinstance(decoded, list) and len(decoded) == 3 and all(isinstance(x, str) for x in decoded):
                return decoded[0], decoded[1], decoded[2], item_id
        except ValueError:
            pass
    kind = args.get("kind")
    path = args.get("path")
    name = args.get("name")
    if isinstance(kind, str) and isinstance(path, str) and isinstance(name, str) and kind in ("symbol", "footprint", "text"):
        return kind, path, name, _conflict_item_id(kind, path, name)
    return None, None, None, None


def do_conflict_source(git_executable, root, args, merge_symbol_lib_fn=None):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    kind, rel_path, name, item_id = _parse_conflict_target(args if isinstance(args, dict) else {})
    if not kind or not rel_path:
        return {"ok": False, "code": "invalid_request", "error": "缺少冲突条目标识"}
    ok_p, _ = _validate_repo_rel_path(root, rel_path)
    if not ok_p:
        return {"ok": False, "code": "invalid_request", "error": "无效的冲突文件路径"}

    stages_map = list_unmerged_stages(git_executable, root)
    stages = stages_map.get(rel_path)
    if not stages:
        return {"ok": False, "code": "not_found", "error": f"文件当前没有未解决的冲突：{rel_path}"}

    if kind == "symbol":
        if merge_symbol_lib_fn is None:
            return {"ok": False, "code": "graphics_unavailable", "error": "宿主图形合并服务不可用"}
        base_s, ours_s, theirs_s, read_err = _read_symbol_stages(git_executable, root, stages)
        if read_err:
            return {"ok": False, "code": read_err, "error": "符号库读取超限或包含无效编码"}
        try:
            merge_res = merge_symbol_lib_fn(base_s, ours_s, theirs_s, None)
        except Exception as error:
            return {"ok": False, "code": getattr(error, "code", "graphics_failed"), "error": str(error)}
        for conflict in merge_res.get("conflicts") or []:
            if conflict.get("name") == name:
                return {
                    "ok": True,
                    "item_id": item_id,
                    "kind": "symbol",
                    "path": rel_path,
                    "name": name,
                    "conflict_kind": conflict.get("kind") or "both_modified",
                    "ours_content": conflict.get("ours_source"),
                    "theirs_content": conflict.get("theirs_source"),
                }
        return {"ok": False, "code": "not_found", "error": f"未找到冲突符号：{name}"}

    if kind == "footprint":
        ours_b, o_trunc = read_blob_bytes(git_executable, root, stages.get(2, ""), limit=2 * 1024 * 1024)
        theirs_b, t_trunc = read_blob_bytes(git_executable, root, stages.get(3, ""), limit=2 * 1024 * 1024)
        if o_trunc or t_trunc:
            return {"ok": False, "code": "payload_too_large", "error": "封装文件超过大小限制"}
        try:
            ours_text = _decode_symbol_bytes(ours_b)
            theirs_text = _decode_symbol_bytes(theirs_b)
        except UnicodeError:
            return {"ok": False, "code": "parse_error", "error": "封装文件包含无效 UTF-8"}
        return {
            "ok": True,
            "item_id": item_id,
            "kind": "footprint",
            "path": rel_path,
            "name": name,
            "conflict_kind": _conflict_kind_from_stages(stages),
            "ours_content": ours_text,
            "theirs_content": theirs_text,
        }

    # Text / generic file preview
    preview_limit = 512 * 1024
    ours_b, o_trunc = read_blob_bytes(git_executable, root, stages.get(2, ""), limit=preview_limit)
    theirs_b, t_trunc = read_blob_bytes(git_executable, root, stages.get(3, ""), limit=preview_limit)
    binary = (ours_b is not None and b"\x00" in ours_b) or (theirs_b is not None and b"\x00" in theirs_b)
    ours_text = None
    theirs_text = None
    diff_text = ""
    if not binary:
        try:
            ours_text = ours_b.decode("utf-8") if ours_b is not None else None
            theirs_text = theirs_b.decode("utf-8") if theirs_b is not None else None
        except UnicodeError:
            binary = True
    if not binary:
        diff_lines = list(difflib.unified_diff(
            (ours_text or "").splitlines(keepends=True),
            (theirs_text or "").splitlines(keepends=True),
            fromfile=f"ours/{rel_path}",
            tofile=f"theirs/{rel_path}",
        ))
        diff_text = "".join(diff_lines)
    return {
        "ok": True,
        "item_id": item_id,
        "kind": "text",
        "path": rel_path,
        "name": name,
        "conflict_kind": _conflict_kind_from_stages(stages),
        "ours_content": ours_text,
        "theirs_content": theirs_text,
        "diff_text": diff_text,
        "binary": binary,
        "truncated": bool(o_trunc or t_trunc),
    }


def _apply_whole_file_choice(git_executable, root, rel_path, abs_path, stages, choice):
    stage_num = 2 if choice == "ours" else 3
    if stage_num not in stages:
        ok, _, err, code = run_git(git_executable, ["rm", "-f", "--", rel_path], cwd=root)
        if not ok:
            return False, code or "git_rm_failed", err
        return True, "", ""
    data, truncated = read_blob_bytes(git_executable, root, stages[stage_num], limit=64 * 1024 * 1024)
    if data is None or truncated:
        flag = "--ours" if choice == "ours" else "--theirs"
        ok_co, _, err_co, code_co = run_git(git_executable, ["checkout", flag, "--", rel_path], cwd=root)
        if not ok_co:
            return False, code_co or "checkout_failed", err_co
    else:
        _write_file_atomic(abs_path, data)
    ok_add, _, err_add, code_add = run_git(git_executable, ["add", "--", rel_path], cwd=root)
    if not ok_add:
        return False, code_add or "git_add_failed", err_add
    return True, "", ""


def do_resolve_conflict(
    git_executable,
    root,
    lib_path="",
    resolutions=None,
    choice_all="",
    manifest_path=".kforge/manifest.json",
    write_manifest_fn=None,
    merge_symbol_lib_fn=None,
):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}

    stages_map = list_unmerged_stages(git_executable, root)
    norm_manifest = manifest_path.replace(os.sep, "/")
    pending = _load_pending_choices(git_executable, root)

    clean_choice_all = (choice_all or "").strip().lower()
    if clean_choice_all and clean_choice_all not in ("ours", "theirs"):
        return {"ok": False, "code": "invalid_choice", "error": f"无效的冲突选择：{choice_all}"}

    explicit_file_choices = {}
    symbol_choices = {}

    if clean_choice_all:
        current_view = do_conflict_items(
            git_executable, root, manifest_path=manifest_path, merge_symbol_lib_fn=merge_symbol_lib_fn
        )
        if not current_view.get("ok"):
            return current_view
        for item in current_view.get("items") or []:
            rel_path = item["path"]
            if item["kind"] == "symbol":
                symbol_choices.setdefault(rel_path, {})[item["name"]] = clean_choice_all
            else:
                explicit_file_choices[rel_path] = clean_choice_all
    else:
        if resolutions is None:
            resolutions = []
        if not isinstance(resolutions, list):
            return {"ok": False, "code": "invalid_request", "error": "resolutions 必须是数组"}
        for entry in resolutions:
            if not isinstance(entry, dict):
                return {"ok": False, "code": "invalid_request", "error": "冲突选项必须是对象"}
            choice = (entry.get("choice") or "").strip().lower()
            if choice not in ("ours", "theirs"):
                return {"ok": False, "code": "invalid_choice", "error": f"无效的冲突选择：{choice}"}
            kind, rel_path, name, _ = _parse_conflict_target(entry)
            if not kind or not rel_path:
                return {"ok": False, "code": "invalid_request", "error": "冲突条目缺少路径或类型"}
            ok_p, _ = _validate_repo_rel_path(root, rel_path)
            if not ok_p:
                return {"ok": False, "code": "invalid_request", "error": "无效的冲突文件路径"}
            if kind == "symbol":
                symbol_choices.setdefault(rel_path, {})[name] = choice
            else:
                explicit_file_choices[rel_path] = choice

    resolved_count = 0

    # Apply file-level choices (.kicad_mod, text, or degraded .kicad_sym).
    for rel_path, choice in explicit_file_choices.items():
        if rel_path == norm_manifest or rel_path not in stages_map:
            continue
        _, abs_path = _validate_repo_rel_path(root, rel_path)
        ok_f, code_f, err_f = _apply_whole_file_choice(
            git_executable, root, rel_path, abs_path, stages_map[rel_path], choice
        )
        if not ok_f:
            return {"ok": False, "code": code_f, "error": err_f}
        pending.pop(rel_path, None)
        resolved_count += 1

    # Apply symbol-level choices for .kicad_sym (including any zero-conflict .kicad_sym).
    sym_paths = set(symbol_choices.keys()) | {
        p for p in stages_map
        if p != norm_manifest and p.lower().endswith(".kicad_sym") and p not in explicit_file_choices
    }
    for rel_path in sorted(sym_paths):
        if rel_path not in stages_map or merge_symbol_lib_fn is None:
            continue
        stages = stages_map[rel_path]
        _, abs_path = _validate_repo_rel_path(root, rel_path)
        base_s, ours_s, theirs_s, read_err = _read_symbol_stages(git_executable, root, stages)
        if read_err:
            continue
        try:
            inspect_res = merge_symbol_lib_fn(base_s, ours_s, theirs_s, None)
        except Exception as error:
            if not _is_fallback_merge_error(error):
                return {"ok": False, "code": getattr(error, "code", "graphics_failed"), "error": str(error)}
            continue

        file_conflicts = inspect_res.get("conflicts") or []
        conflict_names = [c["name"] for c in file_conflicts]
        merged_map = dict(pending.get(rel_path, {}) if isinstance(pending.get(rel_path), dict) else {})
        incoming = symbol_choices.get(rel_path, {})
        for sym_name, choice in incoming.items():
            merged_map[sym_name] = choice
        pending[rel_path] = merged_map

        if all(name in merged_map for name in conflict_names):
            # If one side deleted the entire .kicad_sym file and user chose that side for all conflicts,
            # remove the file cleanly instead of writing an empty shell.
            if (2 not in stages and conflict_names and all(merged_map[n] == "ours" for n in conflict_names)) or (
                3 not in stages and conflict_names and all(merged_map[n] == "theirs" for n in conflict_names)
            ):
                ok_rm, _, err_rm, code_rm = run_git(git_executable, ["rm", "-f", "--", rel_path], cwd=root)
                if not ok_rm:
                    return {"ok": False, "code": code_rm or "git_rm_failed", "error": err_rm}
            else:
                try:
                    final_res = merge_symbol_lib_fn(base_s, ours_s, theirs_s, merged_map)
                except Exception as error:
                    return {"ok": False, "code": getattr(error, "code", "merge_failed"), "error": str(error)}
                merged_text = final_res.get("merged_content")
                if merged_text is None:
                    return {"ok": False, "code": "merge_incomplete", "error": f"符号库仍有未解决冲突：{rel_path}"}
                _write_file_atomic(abs_path, merged_text.encode("utf-8"))
                ok_add, _, err_add, code_add = run_git(git_executable, ["add", "--", rel_path], cwd=root)
                if not ok_add:
                    return {"ok": False, "code": code_add or "git_add_failed", "error": err_add}
            pending.pop(rel_path, None)
            resolved_count += max(1, len(incoming))
        elif incoming:
            resolved_count += len(incoming)

    _save_pending_choices(git_executable, root, pending)

    remaining_files = list_conflict_files(git_executable, root)
    non_manifest = [p for p in remaining_files if p != norm_manifest]
    if not non_manifest:
        if write_manifest_fn:
            ok_m, _ = write_manifest_fn(root, lib_path)
            if not ok_m and norm_manifest in remaining_files:
                run_git(git_executable, ["checkout", "--ours", "--", norm_manifest], cwd=root)
            if os.path.isfile(os.path.join(root, manifest_path)):
                run_git(git_executable, ["add", "--", norm_manifest], cwd=root)
        elif norm_manifest in remaining_files:
            run_git(git_executable, ["checkout", "--ours", "--", norm_manifest], cwd=root)
            run_git(git_executable, ["add", "--", norm_manifest], cwd=root)
        clear_pending_choices(git_executable, root)
        remaining_files = list_conflict_files(git_executable, root)

    remaining_view = do_conflict_items(
        git_executable, root, manifest_path=manifest_path, merge_symbol_lib_fn=merge_symbol_lib_fn
    )
    remaining_items = remaining_view.get("items", []) if remaining_view.get("ok") else []

    return {
        "ok": True,
        "resolved_count": resolved_count,
        "remaining_files": remaining_files,
        "remaining_items": remaining_items,
        "all_resolved": len(remaining_files) == 0,
    }
