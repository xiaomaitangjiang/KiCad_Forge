"""Remote, branch, clone, merge, rebase, and Pull Request operations for git_version."""
import json
import os
import re
import shutil
import subprocess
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


def list_conflict_files(git_executable, root):
    """Return sorted list of unmerged paths from git ls-files -u -z."""
    try:
        proc = subprocess.run(
            [git_executable, "-c", "core.quotepath=false", "ls-files", "-u", "-z"],
            cwd=root,
            capture_output=True,
            timeout=LOCAL_TIMEOUT,
            env=git_env(),
        )
    except (OSError, subprocess.TimeoutExpired):
        return []
    if proc.returncode != 0 or not proc.stdout:
        return []
    paths = set()
    for entry in proc.stdout.split(b"\x00"):
        if not entry or b"\t" not in entry:
            continue
        _, rel = entry.split(b"\t", 1)
        path = rel.decode("utf-8", "replace")
        if path:
            paths.add(path)
    return sorted(paths)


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


def _try_auto_resolve_manifest_only(git_executable, root, lib_path, manifest_path, write_manifest_fn, mode):
    """If .kforge/manifest.json is the sole conflicted file, regenerate and continue."""
    conflicts = list_conflict_files(git_executable, root)
    norm_manifest = manifest_path.replace(os.sep, "/")
    if conflicts != [norm_manifest]:
        return False, conflicts
    if write_manifest_fn:
        ok_m, _ = write_manifest_fn(root, lib_path)
        if not ok_m:
            # Fallback: accept ours for manifest if host API is unreachable in tests
            run_git(git_executable, ["checkout", "--ours", "--", norm_manifest], cwd=root)
    else:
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
    return ok, list_conflict_files(git_executable, root)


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
            manifest_path=".kforge/manifest.json", write_manifest_fn=None):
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
        resolved, remaining = _try_auto_resolve_manifest_only(
            git_executable, root, lib_path, manifest_path, write_manifest_fn, strategy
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
             manifest_path=".kforge/manifest.json", write_manifest_fn=None):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    op = (op or "start").strip().lower()

    if op == "abort":
        ok, out, err, code = run_git(git_executable, ["merge", "--abort"], cwd=root)
        if not ok:
            return {"ok": False, "code": code or "merge_abort_failed", "error": err}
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
            resolved, remaining = _try_auto_resolve_manifest_only(
                git_executable, root, lib_path, manifest_path, write_manifest_fn, "merge"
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
              manifest_path=".kforge/manifest.json", write_manifest_fn=None):
    if not root:
        return {"ok": False, "code": "not_initialized", "error": "当前目录尚未初始化 Git 仓库"}
    op = (op or "start").strip().lower()

    if op == "abort":
        ok, out, err, code = run_git(git_executable, ["rebase", "--abort"], cwd=root)
        if not ok:
            return {"ok": False, "code": code or "rebase_abort_failed", "error": err}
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
            resolved, remaining = _try_auto_resolve_manifest_only(
                git_executable, root, lib_path, manifest_path, write_manifest_fn, "rebase"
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
