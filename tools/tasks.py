#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""任务看板唯一写入入口。

看板 `docs/tasks.md` 由本脚本自动生成，禁止手改；
任务详情为 `<repo>/docs/tasks/<ID>.md`。

所有写操作（add / claim / set）内建 git 同步：
  写前 `git pull --rebase --autostash`，写后 `git add / commit / push`。
非 git 仓库（如自测临时目录）自动跳过同步。

基线分支（`version`，如 `main` / `dev_YYYY_MM_DD` / `feat/xxx`）：记录任务从哪条分支开出。
  add 未给 --version 时按当前 git 分支自动探测；当前分支为 `task/*` 或游离 HEAD 时留空。

用法：
  python3 tools/tasks.py add --id ID --title T [--accept A] [--link L] [--owner O] [--status todo] [--version V]
  python3 tools/tasks.py list [--status S] [--owner O]
  python3 tools/tasks.py show ID
  python3 tools/tasks.py claim ID --owner NAME
  python3 tools/tasks.py set ID [--status todo|doing|review|done] [--owner NAME] [--version V]
  python3 tools/tasks.py remove ID
  python3 tools/tasks.py board
  python3 tools/tasks.py --self-test
"""

from __future__ import annotations

import argparse
import io
import os
import re
import subprocess
import sys
import tempfile
import traceback
import unicodedata
from contextlib import redirect_stderr, redirect_stdout
from datetime import datetime
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TASK_DIR = "docs/tasks"
BOARD_FILE = "docs/tasks.md"
ID_RE = re.compile(r"^[A-Za-z0-9_.-]+$")
VALID_STATUS = ("todo", "doing", "review", "done")
STATUS_ORDER = ("doing", "review", "todo", "done")
CATEGORY_ORDER = ()
CATEGORY_LABELS = {}
FIELDS = ("id", "title", "version", "status", "owner", "updated", "link")


class TaskError(Exception):
    """可预期的用法错误，CLI 层转成 stderr + 退出 1。"""


class SyncError(Exception):
    """git 同步失败。before=True 表示写前失败（未写文件）。"""

    def __init__(self, detail, before):
        super().__init__(detail)
        self.detail = detail
        self.before = before


# ---------------------------------------------------------------- 基础工具


def _now() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


def _check_id(task_id: str) -> None:
    if not ID_RE.match(task_id or ""):
        raise TaskError(f"非法任务 ID：{task_id!r}（仅允许 A-Za-z0-9_.-）")


def _task_path(root, task_id: str) -> Path:
    return Path(root) / TASK_DIR / f"{task_id}.md"


def _board_path(root) -> Path:
    return Path(root) / BOARD_FILE


def _atomic_write(path: Path, text: str) -> None:
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    with open(tmp, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    os.replace(tmp, path)


def _unquote(value: str) -> str:
    if len(value) >= 2 and value[0] == value[-1] and value[0] in ("'", '"'):
        return value[1:-1]
    return value


def _encode(value: str) -> str:
    return '""' if value == "" else value


# ---------------------------------------------------------------- git 同步


def _git(root, *args):
    """执行 git，永不抛异常；失败时返回 returncode != 0 的结果。"""
    try:
        return subprocess.run(
            ["git", "-C", str(root), *args],
            capture_output=True,
            text=True,
        )
    except OSError as exc:
        return subprocess.CompletedProcess([str(arg) for arg in args], 127, "", str(exc))


def _git_detail(result) -> str:
    detail = (result.stderr or "").strip() or (result.stdout or "").strip()
    return detail or f"git 退出码 {result.returncode}"


def detect_version(root) -> str:
    """返回当前 git 分支名；分支为 task/* 或游离 HEAD 时返回空串（不报错）。"""
    result = _git(root, "rev-parse", "--abbrev-ref", "HEAD")
    if result.returncode != 0:
        return ""
    branch = (result.stdout or "").strip()
    if not branch or branch == "HEAD" or branch.startswith("task/"):
        return ""
    return branch


def sync_before(root):
    """写前同步。非 git 仓库返回 None（跳过）；失败返回 stderr 文本。"""
    if _git(root, "rev-parse", "--git-dir").returncode != 0:
        return None
    result = _git(root, "pull", "--rebase", "--autostash")
    if result.returncode != 0:
        return _git_detail(result)
    return None


def sync_after(root, task_id, message, paths):
    """写后 add / commit / push。成功返回 None，失败返回 stderr 文本。"""
    if _git(root, "rev-parse", "--git-dir").returncode != 0:
        return None
    steps = (
        ("add", ["add", *paths]),
        ("commit", ["commit", "-m", message]),
        ("push", ["push"]),
    )
    for _, args in steps:
        result = _git(root, *args)
        if result.returncode != 0:
            return _git_detail(result)
    return None


def _sync_before_or_raise(root):
    detail = sync_before(root)
    if detail is not None:
        raise SyncError(detail, before=True)


def _sync_after_or_raise(root, task_id, message):
    paths = [BOARD_FILE, f"{TASK_DIR}/{task_id}.md"]
    detail = sync_after(root, task_id, message, paths)
    if detail is not None:
        raise SyncError(detail, before=False)


# ---------------------------------------------------------------- 解析/序列化


def parse_task(path):
    """返回 (frontmatter dict, 正文 str)。正文原样保留。"""
    text = Path(path).read_text(encoding="utf-8")
    meta = {}
    body = text
    lines = text.splitlines(keepends=True)
    if lines and lines[0].strip() == "---":
        close = None
        for index in range(1, len(lines)):
            if lines[index].strip() == "---":
                close = index
                break
        if close is not None:
            for raw in lines[1:close]:
                if ":" not in raw:
                    continue
                key, value = raw.split(":", 1)
                meta[key.strip()] = _unquote(value.strip())
            body = "".join(lines[close + 1:])
    for field in FIELDS:
        meta.setdefault(field, "")
    return meta, body


def serialize_task(meta, body: str) -> str:
    lines = ["---"]
    for field in FIELDS:
        lines.append(f"{field}: {_encode(meta.get(field, ''))}")
    lines.append("---")
    return "\n".join(lines) + "\n" + body


def _append_record(body: str, timestamp: str, name: str, action: str) -> str:
    line = f"- {timestamp} {name or '-'}: {action}"
    if body and not body.endswith("\n"):
        body += "\n"
    return body + line + "\n"


def load_tasks(root):
    """读取所有详情文件，返回 [(meta, body), ...]。"""
    directory = Path(root) / TASK_DIR
    items = []
    if directory.is_dir():
        for path in sorted(directory.glob("*.md")):
            try:
                meta, body = parse_task(path)
            except OSError:
                continue
            if not meta.get("id"):
                meta["id"] = path.stem
            items.append((meta, body))
    return items


def _sort_key(meta):
    status = meta.get("status", "")
    rank = STATUS_ORDER.index(status) if status in STATUS_ORDER else len(STATUS_ORDER)
    return (rank, meta.get("id", ""))


def _category(meta) -> str:
    match = re.match(r"[A-Za-z]+", str(meta.get("id", "")))
    return match.group(0).upper() if match else "其它"


def _parent_id(task_id: str) -> str:
    return task_id.rsplit("-", 1)[0] if "-" in task_id else ""


def _tree_key(meta, ids):
    task_id = meta.get("id", "")
    parent = _parent_id(task_id)
    child = 1 if parent and parent in ids else 0
    return (parent if child else task_id, child, task_id)


def _load_commits(root):
    """返回 [(短哈希, 主题), ...]，按时间从新到旧；非 git 仓库返回 []。"""
    result = _git(root, "log", "--all", "--pretty=format:%h%x1f%s")
    if result.returncode != 0:
        return []
    commits = []
    for line in (result.stdout or "").splitlines():
        short, _, subject = line.partition("\x1f")
        if short and subject:
            commits.append((short.strip(), subject.strip()))
    return commits


def _find_commit(commits, task_id):
    """按任务 ID 找交付它的提交；优先 merge task/<ID>，其次最近的非 task: 提交。"""
    if not task_id:
        return ""
    pattern = re.compile(r"(?<![A-Za-z0-9_-])" + re.escape(task_id) + r"(?![A-Za-z0-9_-])")
    fallback = ""
    for short, subject in commits:
        if not pattern.search(subject):
            continue
        if f"merge task/{task_id}" in subject:
            return short
        if subject.startswith("task:") or fallback:
            continue
        fallback = short
    return fallback


# ---------------------------------------------------------------- 看板/列表渲染


def render_board(root) -> str:
    items = [meta for meta, _ in load_tasks(root)]
    items.sort(key=_sort_key)
    commits = _load_commits(root)

    def escape(value) -> str:
        return str(value).replace("|", "\\|").replace("\n", " ").strip()

    groups = {}
    for meta in items:
        groups.setdefault(_category(meta), []).append(meta)
    ordered = [cat for cat in CATEGORY_ORDER if cat in groups]
    ordered.extend(sorted(cat for cat in groups if cat not in CATEGORY_ORDER))

    for group in groups.values():
        ids = {meta.get("id", "") for meta in group}
        group.sort(key=lambda meta: _tree_key(meta, ids))

    lines = [
        "# 任务看板（自动生成，勿手改）",
        "",
        "> 唯一写入方式：`python3 tools/tasks.py <add|claim|set|board>`",
        "> 详情：`docs/tasks/<ID>.md`",
    ]
    for cat in ordered:
        label = CATEGORY_LABELS.get(cat, "")
        lines.append("")
        lines.append(f"## {cat} · {label}" if label else f"## {cat}")
        lines.extend(
            [
                "",
                "| ID | 任务 | 状态 | 基线 | 负责人 | 提交 |",
                "|---|---|---|---|---|---|",
            ]
        )
        ids = {meta.get("id", "") for meta in groups[cat]}
        for meta in groups[cat]:
            task_id = meta.get("id", "")
            shown_id = f"└ {task_id}" if _parent_id(task_id) in ids else task_id
            lines.append(
                "| {} | {} | {} | {} | {} | {} |".format(
                    escape(shown_id),
                    escape(meta.get("title", "")),
                    escape(meta.get("status", "")),
                    escape(meta.get("version", "") or "—"),
                    escape(meta.get("owner", "")),
                    escape(_find_commit(commits, task_id) or "—"),
                )
            )

    counts = {status: 0 for status in VALID_STATUS}
    for meta in items:
        status = meta.get("status", "")
        if status in counts:
            counts[status] += 1
    lines.append("")
    lines.append(
        "统计：todo {} / doing {} / review {} / done {}".format(
            counts["todo"], counts["doing"], counts["review"], counts["done"]
        )
    )
    per_category = []
    for cat in ordered:
        statuses = [meta.get("status", "") for meta in groups[cat]]
        parts = [
            f"{status} {statuses.count(status)}"
            for status in ("todo", "doing")
            if status in statuses
        ]
        if parts:
            per_category.append("{} {}".format(cat, " / ".join(parts)))
    lines.append("分类：" + " · ".join(per_category))
    return "\n".join(lines) + "\n"


def write_board(root) -> Path:
    path = _board_path(root)
    _atomic_write(path, render_board(root))
    return path


def _display_width(text: str) -> int:
    width = 0
    for char in text:
        width += 2 if unicodedata.east_asian_width(char) in ("W", "F") else 1
    return width


def _pad(text: str, width: int) -> str:
    return text + " " * max(0, width - _display_width(text))


def render_list(items) -> str:
    header = ("ID", "状态", "基线", "负责人", "标题")
    rows = [
        (
            str(meta.get("id", "")),
            str(meta.get("status", "")),
            str(meta.get("version", "") or "—"),
            str(meta.get("owner", "")),
            str(meta.get("title", "")),
        )
        for meta in items
    ]
    widths = [_display_width(cell) for cell in header]
    for row in rows:
        for index, cell in enumerate(row):
            widths[index] = max(widths[index], _display_width(cell))

    def fmt(cells):
        joined = " | ".join(_pad(cell, widths[index]) for index, cell in enumerate(cells))
        return joined.rstrip()

    lines = [fmt(header), "-+-".join("-" * width for width in widths)]
    lines.extend(fmt(row) for row in rows)
    return "\n".join(lines)


# ---------------------------------------------------------------- 核心操作


def add_task(root, task_id, title, accept="", link="", owner="", status="todo", version=None):
    _check_id(task_id)
    if status not in VALID_STATUS:
        raise TaskError(f"非法状态：{status}（可选：todo/doing/review/done）")
    path = _task_path(root, task_id)
    if path.exists():
        raise TaskError(f"任务 {task_id} 已存在，未覆盖。")

    _sync_before_or_raise(root)

    if version is None:
        version = detect_version(root)
    now = _now()
    body = "\n## 验收\n"
    if accept:
        body += str(accept).rstrip() + "\n"
    body += "\n## 记录\n"
    body += f"- {now} -: created\n"

    meta = {
        "id": task_id,
        "title": title,
        "version": version,
        "status": status,
        "owner": owner,
        "updated": now,
        "link": link,
    }
    _atomic_write(path, serialize_task(meta, body))
    write_board(root)
    _sync_after_or_raise(root, task_id, f"task: add {task_id}")
    return meta


def claim_task(root, task_id, owner):
    _check_id(task_id)
    if not str(owner or "").strip():
        raise TaskError("claim 需要非空的 --owner。")
    path = _task_path(root, task_id)
    if not path.exists():
        raise TaskError(f"任务 {task_id} 不存在。")

    _sync_before_or_raise(root)

    meta, body = parse_task(path)
    now = _now()
    meta["id"] = meta.get("id") or task_id
    meta["owner"] = owner
    meta["status"] = "doing"
    meta["updated"] = now
    body = _append_record(body, now, owner, "claim")
    _atomic_write(path, serialize_task(meta, body))
    write_board(root)
    _sync_after_or_raise(root, task_id, f"task: claim {task_id} ({owner})")
    return meta


def set_task(root, task_id, status=None, owner=None, version=None):
    _check_id(task_id)
    if status is not None and status not in VALID_STATUS:
        raise TaskError(f"非法状态：{status}（可选：todo/doing/review/done）")
    if status is None and owner is None and version is None:
        raise TaskError("set 至少需要 --status / --owner / --version 之一。")
    path = _task_path(root, task_id)
    if not path.exists():
        raise TaskError(f"任务 {task_id} 不存在。")

    _sync_before_or_raise(root)

    meta, body = parse_task(path)
    now = _now()
    meta["id"] = meta.get("id") or task_id
    if status is not None:
        meta["status"] = status
    if owner is not None:
        meta["owner"] = owner
    if version is not None:
        meta["version"] = version
    meta["updated"] = now
    action = " ".join(
        part
        for part in (
            status or "",
            f"version={version}" if version is not None else "",
        )
        if part
    ) or "owner"
    body = _append_record(body, now, meta.get("owner", ""), action)
    _atomic_write(path, serialize_task(meta, body))
    write_board(root)
    message = f"task: set {task_id}" + (f" {status}" if status else "")
    _sync_after_or_raise(root, task_id, message)
    return meta


def remove_task(root, task_id):
    _check_id(task_id)
    path = _task_path(root, task_id)
    if not path.exists():
        raise TaskError(f"任务 {task_id} 不存在。")

    _sync_before_or_raise(root)

    path.unlink()
    write_board(root)
    _sync_after_or_raise(root, task_id, f"task: remove {task_id}")
    return path


# ---------------------------------------------------------------- CLI 入口


def _report_sync_error(exc: SyncError) -> None:
    if exc.detail:
        sys.stderr.write(exc.detail.rstrip("\n") + "\n")
    if exc.before:
        sys.stderr.write("同步失败，任务未申领\n")
    else:
        sys.stderr.write("已写本地，同步失败，需人工处理\n")


def run_add(root, task_id, title, accept="", link="", owner="", status="todo", version=None) -> int:
    try:
        add_task(
            root,
            task_id,
            title,
            accept=accept,
            link=link,
            owner=owner,
            status=status,
            version=version,
        )
    except SyncError as exc:
        _report_sync_error(exc)
        return 1
    except TaskError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1
    print(f"已添加任务 {task_id}。")
    return 0


def run_list(root, status=None, owner=None) -> int:
    items = [meta for meta, _ in load_tasks(root)]
    if status:
        items = [meta for meta in items if meta.get("status") == status]
    if owner is not None:
        items = [meta for meta in items if meta.get("owner") == owner]
    items.sort(key=_sort_key)
    print(render_list(items))
    return 0


def run_show(root, task_id) -> int:
    try:
        _check_id(task_id)
    except TaskError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1
    path = _task_path(root, task_id)
    if not path.exists():
        print(f"错误：任务 {task_id} 不存在。", file=sys.stderr)
        return 1
    sys.stdout.write(path.read_text(encoding="utf-8"))
    return 0


def run_claim(root, task_id, owner) -> int:
    try:
        claim_task(root, task_id, owner)
    except SyncError as exc:
        _report_sync_error(exc)
        return 1
    except TaskError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1
    print(f"已认领任务 {task_id}（{owner}）。")
    return 0


def run_set(root, task_id, status=None, owner=None, version=None) -> int:
    try:
        set_task(root, task_id, status, owner=owner, version=version)
    except SyncError as exc:
        _report_sync_error(exc)
        return 1
    except TaskError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1
    detail = f" → {status}" if status else ""
    print(f"已更新任务 {task_id}{detail}。")
    return 0


def run_remove(root, task_id) -> int:
    try:
        remove_task(root, task_id)
    except SyncError as exc:
        _report_sync_error(exc)
        return 1
    except TaskError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1
    print(f"已删除任务 {task_id}。")
    return 0


def run_board(root) -> int:
    path = write_board(root)
    print(f"已生成看板：{path}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="tasks.py", description="任务看板唯一写入入口")
    parser.add_argument("--self-test", action="store_true", help="运行内置自测")
    sub = parser.add_subparsers(dest="command")

    p_add = sub.add_parser("add", help="新增任务")
    p_add.add_argument("--id", required=True)
    p_add.add_argument("--title", required=True)
    p_add.add_argument("--accept", default="")
    p_add.add_argument("--link", default="")
    p_add.add_argument("--owner", default="")
    p_add.add_argument("--status", default="todo")
    p_add.add_argument("--version", default=None, help="基线分支，缺省按当前 git 分支探测")

    p_list = sub.add_parser("list", help="列出任务")
    p_list.add_argument("--status")
    p_list.add_argument("--owner")

    p_show = sub.add_parser("show", help="显示任务详情")
    p_show.add_argument("id")

    p_claim = sub.add_parser("claim", help="认领任务")
    p_claim.add_argument("id")
    p_claim.add_argument("--owner", required=True)

    p_set = sub.add_parser("set", help="修改状态/负责人/基线")
    p_set.add_argument("id")
    p_set.add_argument("--status")
    p_set.add_argument("--owner")
    p_set.add_argument("--version")

    p_remove = sub.add_parser("remove", help="删除任务")
    p_remove.add_argument("id")

    sub.add_parser("board", help="重新生成看板")
    return parser


def main(argv=None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if "--self-test" in argv:
        return self_test()

    parser = build_parser()
    args = parser.parse_args(argv)
    root = REPO_ROOT

    if args.command == "add":
        return run_add(
            root,
            args.id,
            args.title,
            args.accept,
            args.link,
            args.owner,
            args.status,
            args.version,
        )
    if args.command == "list":
        return run_list(root, args.status, args.owner)
    if args.command == "show":
        return run_show(root, args.id)
    if args.command == "claim":
        return run_claim(root, args.id, args.owner)
    if args.command == "set":
        return run_set(root, args.id, args.status, args.owner, args.version)
    if args.command == "remove":
        return run_remove(root, args.id)
    if args.command == "board":
        return run_board(root)

    parser.print_help(sys.stderr)
    return 1


# ---------------------------------------------------------------- 自测


def self_test() -> int:
    try:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "tools").mkdir()
            (root / "tools" / "tasks.py").write_text("", encoding="utf-8")
            (root / "docs" / "tasks").mkdir(parents=True)

            with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
                # 1. add 后详情与看板都出现该 ID
                assert run_add(
                    root,
                    "A1",
                    "测试任务",
                    accept="验收内容",
                    link="v1-features.md#p0",
                    version="main",
                ) == 0
                detail = root / "docs" / "tasks" / "A1.md"
                board = root / "docs" / "tasks.md"
                assert detail.is_file()
                assert "A1" in board.read_text(encoding="utf-8")
                assert "## A" in board.read_text(encoding="utf-8")
                # 基线列：表头 + 值都出现在看板
                assert "| 基线 |" in board.read_text(encoding="utf-8")
                assert "main" in board.read_text(encoding="utf-8")
                meta, _ = parse_task(detail)
                assert meta["version"] == "main"
                assert "version: main" in detail.read_text(encoding="utf-8")

                # 2. 重复 add 返回 1 且不覆盖
                before = detail.read_text(encoding="utf-8")
                assert run_add(root, "A1", "重复") == 1
                assert detail.read_text(encoding="utf-8") == before

                # 3. claim 后 status=doing、owner 正确、记录里有 claim
                assert run_claim(root, "A1", "alice") == 0
                meta, body = parse_task(detail)
                assert meta["status"] == "doing"
                assert meta["owner"] == "alice"
                assert "claim" in body and "alice" in body

                # 4. set --status done 生效，且未传的 version 不被改动
                assert run_set(root, "A1", "done") == 0
                meta, _ = parse_task(detail)
                assert meta["status"] == "done"
                assert meta["version"] == "main"

                # 4a. set --version 单独生效，不改 status
                assert run_set(root, "A1", version="feat/base-x") == 0
                meta, _ = parse_task(detail)
                assert meta["version"] == "feat/base-x"
                assert meta["status"] == "done"
                assert "feat/base-x" in board.read_text(encoding="utf-8")

                # 4b. set 不带任何可改字段 → 用法错误
                assert run_set(root, "A1") == 1

                # 5. list --status done 输出包含该 ID 与基线列
                with redirect_stdout(io.StringIO()) as buffer:
                    assert run_list(root, status="done") == 0
                assert "A1" in buffer.getvalue()
                assert "基线" in buffer.getvalue()
                assert "feat/base-x" in buffer.getvalue()

                # 6. 非法 ID 返回 1
                assert run_add(root, "bad id", "x") == 1

                # 7. remove 删除详情与看板条目；重复 remove 返回 1
                assert run_remove(root, "A1") == 0
                assert not detail.exists()
                assert "A1" not in board.read_text(encoding="utf-8")
                assert run_remove(root, "A1") == 1

                # 8. 子任务在看板中缩进显示；未传 --version 时留空并按 — 展示
                assert run_add(root, "A9", "父任务") == 0
                assert run_add(root, "A9-1", "子任务") == 0
                assert "└ A9-1" in board.read_text(encoding="utf-8")
                meta, _ = parse_task(root / "docs" / "tasks" / "A9.md")
                assert meta["version"] == ""
                assert "| — |" in board.read_text(encoding="utf-8")

                # 9. 提交列：非 git 仓库显示占位符
                assert "| 提交 |" in board.read_text(encoding="utf-8")
                assert "| — |" in board.read_text(encoding="utf-8")
    except Exception:
        traceback.print_exc()
        return 1

    print("OK: 12 checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())
