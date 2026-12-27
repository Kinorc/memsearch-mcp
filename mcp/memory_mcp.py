#!/usr/bin/env python3
"""memsearch-mcp — Standalone, zero-dependency MCP server for 3-tier Markdown agent memory.

Works cross-platform (Linux, macOS, and Windows + WSL2) using Python 3.10+ stdlib only.

Environment variables:
  MEMSEARCH_MEMORY_ROOT   Path to Markdown memory root (default: ~/agent-memory)
  MEMSEARCH_BIN           Path to compiled `memsearch` binary (default: <repo>/memsearch)
  MEMSEARCH_WSL_DISTRO    Optional WSL distribution name on Windows (e.g. Ubuntu)
  MEMSEARCH_INDEX_DIR     Optional binary index cache directory override
  MEMSEARCH_TIMEOUT_SEC   Subprocess timeout in seconds (default: 20)
"""

import datetime
import json
import os
import re
import secrets
import subprocess
import sys
import tempfile
import time

# Force UTF-8 on stdio
if hasattr(sys.stdin, "reconfigure"):
    sys.stdin.reconfigure(encoding="utf-8")
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MEMORY_ROOT_HOST = os.path.abspath(
    os.path.expanduser(os.environ.get("MEMSEARCH_MEMORY_ROOT", os.path.join("~", "agent-memory")))
)
DEFAULT_BIN = os.path.join(REPO_ROOT, "memsearch")
MEMSEARCH_BIN = os.environ.get("MEMSEARCH_BIN", DEFAULT_BIN)
WSL_DISTRO = os.environ.get("MEMSEARCH_WSL_DISTRO", "").strip()
MEMSEARCH_INDEX_DIR = os.environ.get("MEMSEARCH_INDEX_DIR", "").strip()
MEMSEARCH_TIMEOUT_SEC = int(os.environ.get("MEMSEARCH_TIMEOUT_SEC", "20"))
MAX_CHARS = 12000
LOG_PATH = os.path.join(tempfile.gettempdir(), "memsearch_mcp.log")

SLUG_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")
DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
MONTH_RE = re.compile(r"^\d{4}-\d{2}$")
WIN_DRIVE_RE = re.compile(r"^([A-Za-z]):[\\/](.*)$")

PIN_CATEGORIES = [
    "Architecture & Invariants",
    "Verified Paths & Commands",
    "Active Gotchas",
    "Pinned Decisions",
]


def log(msg: str) -> None:
    try:
        ts = datetime.datetime.now().isoformat(timespec="seconds")
        with open(LOG_PATH, "a", encoding="utf-8") as f:
            f.write(f"[{ts}] {msg}\n")
    except Exception:
        pass


def send(obj: dict) -> None:
    line = json.dumps(obj, ensure_ascii=False)
    sys.stdout.write(line + "\n")
    sys.stdout.flush()
    log(f"OUT: {line[:300]}")


def truncate(text: str, limit: int = MAX_CHARS) -> str:
    if len(text) <= limit:
        return text
    return text[:limit] + f"\n\n...[truncated {len(text) - limit} chars]"


def win_to_wsl_path(path: str) -> str:
    """Convert a Windows path (C:\\foo\\bar) to WSL (/mnt/c/foo/bar). Pass through POSIX paths."""
    if path.startswith("/"):
        return path
    m = WIN_DRIVE_RE.match(os.path.abspath(path))
    if not m:
        return path.replace("\\", "/")
    drive = m.group(1).lower()
    rest = m.group(2).replace("\\", "/")
    return f"/mnt/{drive}/{rest}"


def normalize_slug(raw: str) -> str:
    return (raw or "").strip().lower().replace(" ", "-")


def normalize_tag(raw: str) -> str:
    t = (raw or "").strip().lstrip("#").lower().replace(" ", "-")
    return re.sub(r"[^a-z0-9_-]", "", t)


def coerce_str_list(val) -> list[str]:
    if not val:
        return []
    if isinstance(val, str):
        return [x.strip() for x in val.splitlines() if x.strip()]
    if isinstance(val, list):
        return [str(x).strip() for x in val if str(x).strip()]
    return [str(val).strip()]


def format_tz_offset(dt: datetime.datetime) -> str:
    offset = dt.utcoffset()
    if offset is None:
        return "+00:00"
    total_minutes = int(offset.total_seconds() // 60)
    sign = "+" if total_minutes >= 0 else "-"
    total_minutes = abs(total_minutes)
    hours, minutes = divmod(total_minutes, 60)
    return f"{sign}{hours:02d}:{minutes:02d}"


def build_memsearch_base_cmd() -> list[str]:
    os.makedirs(MEMORY_ROOT_HOST, exist_ok=True)
    use_wsl = (os.name == "nt") and not MEMSEARCH_BIN.lower().endswith(".exe")

    if use_wsl:
        bin_wsl = win_to_wsl_path(MEMSEARCH_BIN)
        root_wsl = win_to_wsl_path(MEMORY_ROOT_HOST)
        cmd = ["wsl.exe"]
        if WSL_DISTRO:
            cmd.extend(["--distribution", WSL_DISTRO])
        cmd.extend(["--exec", bin_wsl, root_wsl])
        if MEMSEARCH_INDEX_DIR:
            cmd.extend(["--index-dir", win_to_wsl_path(MEMSEARCH_INDEX_DIR)])
        return cmd

    cmd = [MEMSEARCH_BIN, MEMORY_ROOT_HOST]
    if MEMSEARCH_INDEX_DIR:
        cmd.extend(["--index-dir", MEMSEARCH_INDEX_DIR])
    return cmd


def run_memsearch_raw(extra_args: list[str], timeout: int = MEMSEARCH_TIMEOUT_SEC) -> tuple[int, str, str]:
    cmd = build_memsearch_base_cmd() + extra_args
    log(f"MEMSEARCH cmd={cmd}")
    try:
        proc = subprocess.run(
            cmd,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
        )
        return proc.returncode, (proc.stdout or "").strip(), (proc.stderr or "").strip()
    except subprocess.TimeoutExpired:
        return 124, "", f"memsearch timed out after {timeout}s."
    except Exception as exc:
        return 1, "", f"Failed to execute memsearch: {exc}"


def trigger_index_update(rel_path: str) -> bool:
    clean_rel = rel_path.replace("\\", "/")
    rc, _out, err = run_memsearch_raw(["--update-file", clean_rel], timeout=15)
    if rc != 0:
        log(f"WARN index update failed for {clean_rel}: {err}")
        return False
    return True


def acquire_lock(lock_path: str, timeout_sec: float = 5.0) -> int:
    os.makedirs(os.path.dirname(lock_path), exist_ok=True)
    deadline = time.monotonic() + timeout_sec
    while True:
        try:
            fd = os.open(lock_path, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.write(fd, f"{os.getpid()}\n".encode("ascii"))
            return fd
        except FileExistsError:
            try:
                if time.time() - os.path.getmtime(lock_path) > 30.0:
                    os.remove(lock_path)
                    continue
            except OSError:
                pass
            if time.monotonic() >= deadline:
                raise TimeoutError(f"Timed out waiting for lock {lock_path}")
            time.sleep(0.05)


def release_lock(lock_fd: int | None, lock_path: str) -> None:
    if lock_fd is not None:
        try:
            os.close(lock_fd)
        except OSError:
            pass
        try:
            os.remove(lock_path)
        except OSError:
            pass


def atomic_write_text(target_path: str, content: str) -> None:
    os.makedirs(os.path.dirname(target_path), exist_ok=True)
    tmp_path = f"{target_path}.tmp.{os.getpid()}.{secrets.token_hex(3)}"
    with open(tmp_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp_path, target_path)


def project_root_host(project: str) -> str:
    if project == "global":
        return os.path.join(MEMORY_ROOT_HOST, "global")
    return os.path.join(MEMORY_ROOT_HOST, "projects", project)


# ------------------------- Tool 1: search_memory -------------------------


def handle_search_memory(args: dict) -> tuple[int, str]:
    query = str(args.get("query") or "").strip()
    project = normalize_slug(str(args.get("project") or ""))
    agent = str(args.get("agent") or "").strip().lower()
    file_filter = str(args.get("file") or "").strip()
    tier = str(args.get("tier") or "").strip().lower()
    importance = str(args.get("importance") or "").strip().lower()
    from_date = str(args.get("from_date") or "").strip()
    to_date = str(args.get("to_date") or "").strip()
    mode = str(args.get("mode") or "snippet").strip().lower()
    sort_mode = str(args.get("sort") or "relevance").strip().lower()
    sync_mode = str(args.get("sync") or "auto").strip().lower()
    output_format = str(args.get("output_format") or "json").strip().lower()
    active_only = bool(args.get("active_only", False))
    include_all = bool(args.get("include_all", False))

    if project and not SLUG_RE.match(project):
        return 1, f"Error: Invalid 'project' slug '{project}'."
    if from_date and not DATE_RE.match(from_date):
        return 1, f"Error: Invalid 'from_date' '{from_date}' (expected YYYY-MM-DD)."
    if to_date and not DATE_RE.match(to_date):
        return 1, f"Error: Invalid 'to_date' '{to_date}' (expected YYYY-MM-DD)."
    if from_date and to_date and from_date > to_date:
        return 1, "Error: 'from_date' must be <= 'to_date'."
    if tier and tier not in ("brief", "turn", "digest"):
        return 1, f"Error: Invalid 'tier' '{tier}' (expected brief|turn|digest)."
    if importance and importance not in ("critical", "normal", "ephemeral"):
        return 1, f"Error: Invalid 'importance' '{importance}' (expected critical|normal|ephemeral)."
    if mode not in ("index", "snippet", "section"):
        return 1, f"Error: Invalid 'mode' '{mode}' (expected index|snippet|section)."
    if sort_mode not in ("relevance", "newest"):
        return 1, f"Error: Invalid 'sort' '{sort_mode}' (expected relevance|newest)."
    if sync_mode not in ("auto", "none", "rebuild"):
        return 1, f"Error: Invalid 'sync' '{sync_mode}' (expected auto|none|rebuild)."
    if output_format not in ("json", "text"):
        return 1, f"Error: Invalid 'output_format' '{output_format}' (expected json|text)."

    try:
        limit = max(1, min(30, int(args.get("limit", 8))))
        max_chars = max(500, min(12000, int(args.get("max_chars", 4000))))
        context_lines = max(0, min(20, int(args.get("context_lines", 2))))
    except (TypeError, ValueError) as exc:
        return 1, f"Error: Invalid numeric option: {exc}"

    raw_tags = args.get("tags") or []
    if isinstance(raw_tags, str):
        raw_tags = [t for t in re.split(r"[\s,]+", raw_tags) if t]
    tags = []
    for rt in raw_tags:
        nt = normalize_tag(str(rt))
        if nt and nt not in tags:
            tags.append(nt)

    extra = [
        "--mode",
        mode,
        "--format",
        output_format,
        "--sort",
        sort_mode,
        "--sync",
        sync_mode,
        "--limit",
        str(limit),
        "--max-chars",
        str(max_chars),
        "--context",
        str(context_lines),
    ]
    if query:
        extra.extend(["--query", query])
    if project:
        extra.extend(["--project", project])
    if agent:
        extra.extend(["--agent", agent])
    if file_filter:
        extra.extend(["--file", file_filter])
    if tier:
        extra.extend(["--tier", tier])
    if importance:
        extra.extend(["--importance", importance])
    if from_date:
        extra.extend(["--from", from_date])
    if to_date:
        extra.extend(["--to", to_date])
    for t in tags:
        extra.extend(["--tag", t])
    if active_only:
        extra.append("--active-only")
    if include_all:
        extra.append("--all")

    rc, out, err = run_memsearch_raw(extra)
    if rc == 124:
        return 124, json.dumps({"ok": False, "error": "timeout", "message": err})
    if rc != 0:
        return rc, json.dumps(
            {
                "ok": False,
                "error": "memsearch_failed",
                "exit_code": rc,
                "stderr": truncate(err or out or "(no output)", 2000),
            }
        )

    if output_format == "json":
        try:
            parsed = json.loads(out)
            return 0, json.dumps(parsed, ensure_ascii=False)
        except json.JSONDecodeError:
            return 1, json.dumps(
                {"ok": False, "error": "invalid_json", "raw_output": truncate(out, 2000)}
            )

    return 0, truncate(out or "(no matches)", max_chars + 256)


# ------------------------- Tool 2: log_memory -------------------------


def handle_log_memory(args: dict) -> tuple[int, str]:
    project = normalize_slug(str(args.get("project") or ""))
    agent = normalize_slug(str(args.get("agent") or ""))
    title = " ".join(str(args.get("title") or "").splitlines()).strip()
    summary = " ".join(str(args.get("summary") or "").splitlines()).strip()
    standalone_slug = normalize_slug(str(args.get("standalone_slug") or ""))
    importance = str(args.get("importance") or "normal").strip().lower()

    if not project or not SLUG_RE.match(project):
        return 1, "Error: 'project' is required and must be a valid lowercase slug (e.g. 'my-project' or 'global')."
    if not agent or not SLUG_RE.match(agent):
        return 1, "Error: 'agent' is required (e.g. 'assistant', 'codex', 'claude', 'grok')."
    if not title:
        return 1, "Error: 'title' is required."
    if not summary:
        return 1, "Error: 'summary' is required."
    if standalone_slug and not SLUG_RE.match(standalone_slug):
        return 1, "Error: 'standalone_slug' must be lowercase letters, digits, '-' or '_'."
    if importance not in ("normal", "critical", "ephemeral"):
        return 1, "Error: 'importance' must be normal, critical, or ephemeral."

    co_authors = [normalize_slug(c) for c in coerce_str_list(args.get("co_authors")) if normalize_slug(c)]
    raw_tags = args.get("tags") or []
    if isinstance(raw_tags, str):
        raw_tags = [t for t in re.split(r"[\s,]+", raw_tags) if t]
    tags = []
    for rt in raw_tags:
        nt = normalize_tag(str(rt))
        if nt and nt not in tags:
            tags.append(nt)

    supersedes = coerce_str_list(args.get("supersedes"))
    decisions = coerce_str_list(args.get("decisions"))
    files_changed = coerce_str_list(args.get("files_changed"))
    verification = coerce_str_list(args.get("verification"))
    open_issues = coerce_str_list(args.get("open_issues"))
    next_steps = coerce_str_list(args.get("next_steps"))

    now = datetime.datetime.now().astimezone()
    date_str = now.strftime("%Y-%m-%d")
    year_str = now.strftime("%Y")
    month_str = now.strftime("%m")
    hm_str = now.strftime("%H:%M")
    compact_ts = now.strftime("%Y%m%d-%H%M%S")
    tz_str = format_tz_offset(now)
    iso_ts = now.isoformat(timespec="seconds")
    turn_id = f"{project}-{compact_ts}-{secrets.token_hex(2)}"

    target_dir = os.path.join(project_root_host(project), year_str, month_str)
    os.makedirs(target_dir, exist_ok=True)

    filename = f"{date_str}_{agent}_{standalone_slug}.md" if standalone_slug else f"{date_str}.md"
    target_path = os.path.join(target_dir, filename)
    lock_path = target_path + ".lock"

    agent_line = f"{agent} (co-authors: {', '.join(co_authors)})" if co_authors else agent
    tags_line = " ".join(f"#{t}" for t in tags) if tags else f"#{project}"

    entry_lines = [
        f"## [{hm_str}] ({agent}) {title}",
        "",
        f"- **ID:** `{turn_id}`",
        f"- **Timestamp:** {iso_ts}",
        f"- **Agent:** {agent_line}",
        f"- **Importance:** {importance}",
        f"- **Tags:** {tags_line}",
    ]
    if supersedes:
        entry_lines.append(f"- **Supersedes:** {', '.join(supersedes)}")
    entry_lines.append(f"- **Summary:** {summary}")

    def append_bullet_section(label: str, items: list[str], default_none: bool = False) -> None:
        if items:
            entry_lines.append(f"- **{label}:**")
            for item in items:
                clean_item = " ".join(item.splitlines()).strip()
                entry_lines.append(f"  - {clean_item}")
        elif default_none:
            entry_lines.append(f"- **{label}:**")
            entry_lines.append("  - None.")

    append_bullet_section("Decisions", decisions)
    append_bullet_section("Files Changed", files_changed)
    append_bullet_section("Verification", verification)
    append_bullet_section("Open Issues", open_issues, default_none=True)
    append_bullet_section("Next Steps", next_steps)
    entry_block = "\n".join(entry_lines) + "\n"

    lock_fd = None
    try:
        lock_fd = acquire_lock(lock_path)
        existed = os.path.exists(target_path) and os.path.getsize(target_path) > 0
        if not existed:
            header = (
                "---\n"
                f"date: {date_str}\n"
                f"project: {project}\n"
                f"tz: {tz_str}\n"
                "---\n\n"
                f"# {date_str} — {project}\n\n"
            )
            with open(target_path, "w", encoding="utf-8", newline="\n") as f:
                f.write(header)
                f.write(entry_block)
                f.flush()
                os.fsync(f.fileno())
            write_mode = "created"
        else:
            with open(target_path, "rb+") as f:
                f.seek(0, os.SEEK_END)
                size = f.tell()
                tail = b""
                if size >= 2:
                    f.seek(-2, os.SEEK_END)
                    tail = f.read(2)
                elif size == 1:
                    f.seek(-1, os.SEEK_END)
                    tail = f.read(1)
            prefix = "" if tail.endswith(b"\n\n") else ("\n" if tail.endswith(b"\n") else "\n\n")
            with open(target_path, "a", encoding="utf-8", newline="\n") as f:
                f.write(prefix)
                f.write(entry_block)
                f.flush()
                os.fsync(f.fileno())
            write_mode = "appended"
    except Exception as exc:
        return 1, json.dumps({"ok": False, "error": "write_failed", "message": str(exc)})
    finally:
        release_lock(lock_fd, lock_path)

    rel_path = os.path.relpath(target_path, MEMORY_ROOT_HOST).replace("\\", "/")
    index_updated = trigger_index_update(rel_path)

    return 0, json.dumps(
        {
            "ok": True,
            "id": turn_id,
            "mode": write_mode,
            "path": target_path,
            "rel_path": rel_path,
            "project": project,
            "agent": agent,
            "importance": importance,
            "timestamp": iso_ts,
            "index_updated": index_updated,
        },
        ensure_ascii=False,
    )


# ------------------------- Tool 3 & 4: Tier 0 Briefs -------------------------


def parse_brief_pins(text: str) -> tuple[str, list[dict]]:
    updated = ""
    lines = text.splitlines()
    idx = 0
    if lines and lines[0].strip() == "---":
        for i in range(1, min(len(lines), 30)):
            if lines[i].strip() == "---":
                idx = i + 1
                break
            if lines[i].lower().startswith("updated:"):
                updated = lines[i].split(":", 1)[1].strip()

    pins: list[dict] = []
    cur: dict | None = None
    body_lines: list[str] = []

    def flush_pin() -> None:
        nonlocal cur, body_lines
        if cur is not None:
            while body_lines and not body_lines[-1].strip():
                body_lines.pop()
            cur["content"] = "\n".join(body_lines).strip()
            pins.append(cur)
        cur = None
        body_lines = []

    for line in lines[idx:]:
        if line.startswith("## "):
            flush_pin()
            raw_heading = line[3:].strip()
            title = raw_heading
            if title.startswith("[PINNED]"):
                title = title[len("[PINNED]") :].strip()
            cur = {
                "pin_id": "",
                "title": title,
                "category": "Pinned Decisions",
                "tags": [],
                "source_turn_id": "",
                "updated": "",
                "content": "",
            }
            continue
        if cur is None:
            continue
        s = line.strip()
        if s.startswith("- **ID:**"):
            cur["pin_id"] = s.split(":**", 1)[1].strip().strip("`")
        elif s.startswith("- **Category:**"):
            cur["category"] = s.split(":**", 1)[1].strip()
        elif s.startswith("- **Tags:**"):
            cur["tags"] = [normalize_tag(t) for t in s.split(":**", 1)[1].split() if normalize_tag(t)]
        elif s.startswith("- **Source Turn:**"):
            cur["source_turn_id"] = s.split(":**", 1)[1].strip().strip("`")
        elif s.startswith("- **Updated:**"):
            cur["updated"] = s.split(":**", 1)[1].strip()
        elif s.startswith("- **Importance:**"):
            continue
        elif s.startswith("- **Summary:**"):
            body_lines.append(s.split(":**", 1)[1].strip())
        else:
            if body_lines or s:
                body_lines.append(line)

    flush_pin()
    return updated, pins


def render_brief_markdown(project: str, updated_iso: str, pins: list[dict]) -> str:
    date_str = updated_iso[:10] if len(updated_iso) >= 10 else datetime.datetime.now().strftime("%Y-%m-%d")
    out = [
        "---",
        "schema: 1",
        f"project: {project}",
        "tier: brief",
        f"date: {date_str}",
        f"updated: {updated_iso}",
        "---",
        "",
        f"# {project} — Living Project Brief",
        "",
    ]

    cat_order = {c: i for i, c in enumerate(PIN_CATEGORIES)}
    sorted_pins = sorted(
        pins,
        key=lambda p: (cat_order.get(p.get("category", ""), 99), p.get("pin_id", "")),
    )

    for p in sorted_pins:
        tags_str = " ".join(f"#{t}" for t in p.get("tags", [])) or f"#{project}"
        content_lines = [l.rstrip() for l in p.get("content", "").splitlines()]
        summary_line = content_lines[0].strip() if content_lines else p.get("title", "")
        extra_lines = content_lines[1:] if len(content_lines) > 1 else []

        out.append(f"## [PINNED] {p['title']}")
        out.append("")
        out.append(f"- **ID:** `{p['pin_id']}`")
        out.append(f"- **Category:** {p.get('category', 'Pinned Decisions')}")
        out.append("- **Importance:** critical")
        out.append(f"- **Tags:** {tags_str}")
        if p.get("source_turn_id"):
            out.append(f"- **Source Turn:** `{p['source_turn_id']}`")
        if p.get("updated"):
            out.append(f"- **Updated:** {p['updated']}")
        out.append(f"- **Summary:** {summary_line}")
        if extra_lines:
            out.extend(extra_lines)
        out.append("")

    return "\n".join(out).rstrip() + "\n"


def handle_pin_memory(args: dict) -> tuple[int, str]:
    project = normalize_slug(str(args.get("project") or ""))
    raw_pin_id = normalize_slug(str(args.get("pin_id") or ""))
    remove_flag = bool(args.get("remove", False))
    title = " ".join(str(args.get("title") or "").splitlines()).strip()
    content = str(args.get("content") or "").strip()
    category = str(args.get("category") or "Pinned Decisions").strip()
    source_turn_id = str(args.get("source_turn_id") or "").strip()

    if not project or not SLUG_RE.match(project):
        return 1, "Error: 'project' is required and must be a valid lowercase slug."
    if not raw_pin_id or not SLUG_RE.match(raw_pin_id):
        return 1, "Error: 'pin_id' is required and must be a valid lowercase slug."
    if not remove_flag and (not title or not content):
        return 1, "Error: 'title' and 'content' are required unless remove=true."
    if category not in PIN_CATEGORIES:
        category = "Pinned Decisions"

    full_pin_id = raw_pin_id if raw_pin_id.startswith("pin-") else f"pin-{project}-{raw_pin_id}"

    raw_tags = args.get("tags") or []
    if isinstance(raw_tags, str):
        raw_tags = [t for t in re.split(r"[\s,]+", raw_tags) if t]
    tags = []
    for rt in raw_tags:
        nt = normalize_tag(str(rt))
        if nt and nt not in tags:
            tags.append(nt)

    now_iso = datetime.datetime.now().astimezone().isoformat(timespec="seconds")
    brief_path = os.path.join(project_root_host(project), "MEMORY.md")
    lock_path = brief_path + ".lock"

    lock_fd = None
    try:
        lock_fd = acquire_lock(lock_path)
        existing_pins: list[dict] = []
        if os.path.exists(brief_path):
            with open(brief_path, "r", encoding="utf-8") as f:
                _upd, existing_pins = parse_brief_pins(f.read())

        matched_idx = None
        for i, ep in enumerate(existing_pins):
            if ep.get("pin_id") in (full_pin_id, raw_pin_id):
                matched_idx = i
                break

        if remove_flag:
            if matched_idx is None:
                return 0, json.dumps({"ok": True, "action": "not_found", "pin_id": full_pin_id})
            existing_pins.pop(matched_idx)
            action = "removed"
        else:
            new_pin = {
                "pin_id": full_pin_id,
                "title": title,
                "category": category,
                "tags": tags,
                "source_turn_id": source_turn_id,
                "updated": now_iso,
                "content": content,
            }
            if matched_idx is not None:
                existing_pins[matched_idx] = new_pin
                action = "updated"
            else:
                existing_pins.append(new_pin)
                action = "created"

        rendered = render_brief_markdown(project, now_iso, existing_pins)
        atomic_write_text(brief_path, rendered)
    except Exception as exc:
        return 1, json.dumps({"ok": False, "error": "pin_failed", "message": str(exc)})
    finally:
        release_lock(lock_fd, lock_path)

    rel_path = os.path.relpath(brief_path, MEMORY_ROOT_HOST).replace("\\", "/")
    index_updated = trigger_index_update(rel_path)
    return 0, json.dumps(
        {
            "ok": True,
            "action": action,
            "pin_id": full_pin_id,
            "path": brief_path,
            "rel_path": rel_path,
            "total_pins": len(existing_pins),
            "updated": now_iso,
            "index_updated": index_updated,
        },
        ensure_ascii=False,
    )


def handle_get_project_brief(args: dict) -> tuple[int, str]:
    project = normalize_slug(str(args.get("project") or ""))
    if not project or not SLUG_RE.match(project):
        return 1, "Error: 'project' is required and must be a valid lowercase slug (or 'global')."

    try:
        recent_turns = max(0, min(10, int(args.get("recent_turns", 3))))
        max_chars = max(500, min(12000, int(args.get("max_chars", 5000))))
    except (TypeError, ValueError) as exc:
        return 1, f"Error: Invalid numeric option: {exc}"

    brief_path = os.path.join(project_root_host(project), "MEMORY.md")
    has_brief = os.path.exists(brief_path)
    updated = ""
    pins: list[dict] = []
    brief_md = ""
    if has_brief:
        with open(brief_path, "r", encoding="utf-8") as f:
            brief_md = f.read()
        updated, pins = parse_brief_pins(brief_md)

    recent_list = []
    if recent_turns > 0:
        rc, out, _err = run_memsearch_raw(
            [
                "--project",
                project,
                "--tier",
                "turn",
                "--active-only",
                "--sort",
                "newest",
                "--mode",
                "index",
                "--format",
                "json",
                "--limit",
                str(recent_turns),
                "--max-chars",
                "8000",
            ]
        )
        if rc == 0 and out:
            try:
                parsed = json.loads(out)
                for r in parsed.get("results", []):
                    recent_list.append(
                        {
                            "id": r.get("id", ""),
                            "date": r.get("date", ""),
                            "agent": r.get("agent", ""),
                            "heading": r.get("heading", ""),
                            "tags": r.get("tags", []),
                            "summary": r.get("summary", ""),
                        }
                    )
            except json.JSONDecodeError:
                pass

    source_turn_ids = sorted({p["source_turn_id"] for p in pins if p.get("source_turn_id")})
    payload = {
        "ok": True,
        "project": project,
        "has_brief": has_brief,
        "brief_path": brief_path if has_brief else "",
        "updated": updated,
        "pin_count": len(pins),
        "source_turn_ids": source_turn_ids,
        "brief_markdown": brief_md,
        "recent_turns": recent_list,
    }
    serialized = json.dumps(payload, ensure_ascii=False)
    if len(serialized) > max_chars:
        overhead = len(serialized) - len(brief_md)
        brief_budget = max(200, max_chars - overhead - 40)
        payload["brief_markdown"] = truncate(brief_md, brief_budget)
        payload["truncated"] = True
        serialized = json.dumps(payload, ensure_ascii=False)
    return 0, serialized


# ------------------------- Tool 5: supersede_memory -------------------------


def handle_supersede_memory(args: dict) -> tuple[int, str]:
    old_id = str(args.get("old_id") or "").strip().strip("`")
    new_id = str(args.get("new_id") or "").strip().strip("`")
    reason = " ".join(str(args.get("reason") or "").splitlines()).strip()
    agent = normalize_slug(str(args.get("agent") or "assistant"))

    if not old_id or not new_id:
        return 1, "Error: Both 'old_id' and 'new_id' are required."
    if old_id == new_id:
        return 1, "Error: 'old_id' and 'new_id' cannot be identical (self-cycle)."

    sup_path = os.path.join(MEMORY_ROOT_HOST, "_supersessions.jsonl")
    lock_path = sup_path + ".lock"
    now_iso = datetime.datetime.now().astimezone().isoformat(timespec="seconds")

    lock_fd = None
    try:
        lock_fd = acquire_lock(lock_path)
        edges: dict[str, str] = {}
        if os.path.exists(sup_path):
            with open(sup_path, "r", encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        rec = json.loads(line)
                        oid = rec.get("old_id", "")
                        nid = rec.get("new_id", "")
                        if oid and nid:
                            edges[oid] = nid
                    except json.JSONDecodeError:
                        continue

        if edges.get(old_id) == new_id:
            return 0, json.dumps(
                {
                    "ok": True,
                    "status": "already_exists",
                    "old_id": old_id,
                    "new_id": new_id,
                }
            )

        cursor = new_id
        seen = {old_id}
        while cursor in edges:
            nxt = edges[cursor]
            if nxt in seen:
                return 1, json.dumps(
                    {
                        "ok": False,
                        "error": "cycle_detected",
                        "message": f"Superseding '{old_id}' -> '{new_id}' would create a cycle via '{nxt}'.",
                    }
                )
            seen.add(cursor)
            cursor = nxt

        record = {
            "timestamp": now_iso,
            "old_id": old_id,
            "new_id": new_id,
            "agent": agent,
            "reason": reason,
        }
        os.makedirs(os.path.dirname(sup_path), exist_ok=True)
        with open(sup_path, "a", encoding="utf-8", newline="\n") as f:
            f.write(json.dumps(record, ensure_ascii=False) + "\n")
            f.flush()
            os.fsync(f.fileno())
    except Exception as exc:
        return 1, json.dumps({"ok": False, "error": "supersede_failed", "message": str(exc)})
    finally:
        release_lock(lock_fd, lock_path)

    index_updated = trigger_index_update("_supersessions.jsonl")
    return 0, json.dumps(
        {
            "ok": True,
            "status": "recorded",
            "old_id": old_id,
            "new_id": new_id,
            "ledger_path": sup_path,
            "timestamp": now_iso,
            "index_updated": index_updated,
        },
        ensure_ascii=False,
    )


# ------------------------- Tool 6: compact_memory -------------------------


def load_supersession_map() -> dict[str, str]:
    sup_path = os.path.join(MEMORY_ROOT_HOST, "_supersessions.jsonl")
    edges: dict[str, str] = {}
    if not os.path.exists(sup_path):
        return edges
    with open(sup_path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rec = json.loads(line)
                if rec.get("old_id") and rec.get("new_id"):
                    edges[rec["old_id"]] = rec["new_id"]
            except json.JSONDecodeError:
                continue
    return edges


def parse_turns_for_compaction(file_path: str, rel_path: str) -> list[dict]:
    with open(file_path, "r", encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()

    turns: list[dict] = []
    cur: dict | None = None
    in_fence = False
    active_list_key: str | None = None

    def flush() -> None:
        nonlocal cur, active_list_key
        if cur is not None:
            if not cur["id"]:
                cur["id"] = f"{rel_path}#L{cur['start_line']}"
            turns.append(cur)
        cur = None
        active_list_key = None

    for idx, line in enumerate(lines, start=1):
        s = line.strip()
        if s.startswith("```") or s.startswith("~~~"):
            in_fence = not in_fence
            continue
        if not in_fence and line.startswith("## "):
            flush()
            cur = {
                "id": "",
                "start_line": idx,
                "rel_path": rel_path,
                "heading": line[3:].strip(),
                "timestamp": "",
                "agent": "",
                "importance": "normal",
                "tags": [],
                "supersedes": [],
                "summary": "",
                "decisions": [],
                "files_changed": [],
                "open_issues": [],
            }
            continue
        if cur is None or in_fence:
            continue

        if s.startswith("- **ID:**"):
            cur["id"] = s.split(":**", 1)[1].strip().strip("`")
            active_list_key = None
        elif s.startswith("- **Timestamp:**"):
            cur["timestamp"] = s.split(":**", 1)[1].strip()
            active_list_key = None
        elif s.startswith("- **Agent:**"):
            cur["agent"] = s.split(":**", 1)[1].strip()
            active_list_key = None
        elif s.startswith("- **Importance:**"):
            cur["importance"] = s.split(":**", 1)[1].strip().lower()
            active_list_key = None
        elif s.startswith("- **Tags:**"):
            cur["tags"] = [normalize_tag(t) for t in s.split(":**", 1)[1].split() if normalize_tag(t)]
            active_list_key = None
        elif s.startswith("- **Supersedes:**"):
            raw = s.split(":**", 1)[1].strip()
            cur["supersedes"] = [x.strip().strip("`") for x in re.split(r"[\s,]+", raw) if x.strip()]
            active_list_key = None
        elif s.startswith("- **Summary:**"):
            cur["summary"] = s.split(":**", 1)[1].strip()
            active_list_key = None
        elif s.startswith("- **Decisions:**"):
            active_list_key = "decisions"
        elif s.startswith("- **Files Changed:**"):
            active_list_key = "files_changed"
        elif s.startswith("- **Open Issues:**"):
            active_list_key = "open_issues"
        elif s.startswith("- **"):
            active_list_key = None
        elif active_list_key and (s.startswith("- ") or s.startswith("* ")):
            item = s[2:].strip()
            if item and item.lower() not in ("none", "none."):
                cur[active_list_key].append(item)

    flush()
    return turns


def handle_compact_memory(args: dict) -> tuple[int, str]:
    project = normalize_slug(str(args.get("project") or ""))
    month = str(args.get("month") or "").strip()
    include_superseded = bool(args.get("include_superseded", False))
    dry_run = bool(args.get("dry_run", False))

    if not project or not SLUG_RE.match(project):
        return 1, "Error: 'project' is required and must be a valid lowercase slug (or 'global')."
    if not MONTH_RE.match(month):
        return 1, "Error: 'month' is required in YYYY-MM format (e.g. '2026-12')."

    year_str, month_str = month.split("-")
    month_dir = os.path.join(project_root_host(project), year_str, month_str)
    if not os.path.isdir(month_dir):
        return 0, json.dumps(
            {
                "ok": True,
                "action": "no_files",
                "project": project,
                "month": month,
                "turns_found": 0,
            }
        )

    source_files = sorted(
        f
        for f in os.listdir(month_dir)
        if f.lower().endswith(".md") and not f.lower().startswith("_digest_") and not f.startswith("_")
    )

    all_turns: list[dict] = []
    for fname in source_files:
        fpath = os.path.join(month_dir, fname)
        rel = os.path.relpath(fpath, MEMORY_ROOT_HOST).replace("\\", "/")
        all_turns.extend(parse_turns_for_compaction(fpath, rel))

    if not all_turns:
        return 0, json.dumps(
            {
                "ok": True,
                "action": "no_turns",
                "project": project,
                "month": month,
                "turns_found": 0,
            }
        )

    sup_map = load_supersession_map()
    for t in all_turns:
        for old_id in t["supersedes"]:
            sup_map[old_id] = t["id"]

    all_turns.sort(key=lambda t: (t["timestamp"] or t["rel_path"], t["id"]))

    active_turns = []
    superseded_count = 0
    for t in all_turns:
        if t["id"] in sup_map:
            superseded_count += 1
            if not include_superseded:
                continue
        active_turns.append(t)

    tag_counts: dict[str, int] = {}
    decisions: list[str] = []
    files_touched: list[str] = []
    open_issues: list[str] = []
    source_ids: list[str] = []

    for t in active_turns:
        source_ids.append(t["id"])
        for tg in t["tags"]:
            tag_counts[tg] = tag_counts.get(tg, 0) + 1
        for dec in t["decisions"]:
            if dec not in decisions:
                decisions.append(dec)
        for fc in t["files_changed"]:
            if fc not in files_touched:
                files_touched.append(fc)
        for oi in t["open_issues"]:
            if oi not in open_issues:
                open_issues.append(oi)

    top_tags = [k for k, _v in sorted(tag_counts.items(), key=lambda kv: (-kv[1], kv[0]))[:12]]
    now_iso = datetime.datetime.now().astimezone().isoformat(timespec="seconds")
    latest_date = f"{month}-01"
    for t in reversed(all_turns):
        if len(t["timestamp"]) >= 10 and DATE_RE.match(t["timestamp"][:10]):
            latest_date = t["timestamp"][:10]
            break

    digest_path = os.path.join(month_dir, f"_DIGEST_{month}.md")
    digest_id = f"digest-{project}-{month}"
    tags_line = " ".join(f"#{t}" for t in top_tags) if top_tags else f"#{project}"
    summary_text = (
        f"Non-destructive monthly digest of {len(active_turns)} active turns "
        f"({superseded_count} superseded excluded) across {len(source_files)} daily logs in {month}."
    )

    md_lines = [
        "---",
        f"date: {latest_date}",
        f"project: {project}",
        "tier: digest",
        f"month: {month}",
        f"generated: {now_iso}",
        "---",
        "",
        f"# {month} Monthly Digest — {project}",
        "",
        f"## [{month}] Monthly Rollup ({len(active_turns)} active turns)",
        "",
        f"- **ID:** `{digest_id}`",
        f"- **Timestamp:** {now_iso}",
        "- **Agent:** system (compactor)",
        f"- **Tags:** {tags_line} #digest",
        f"- **Source IDs:** {', '.join(source_ids)}",
        f"- **Summary:** {summary_text}",
    ]

    if decisions:
        md_lines.append("- **Key Decisions:**")
        for d in decisions[:25]:
            md_lines.append(f"  - {d}")
    if files_touched:
        md_lines.append("- **Files Touched:**")
        for fitem in files_touched[:25]:
            md_lines.append(f"  - {fitem}")
    if open_issues:
        md_lines.append("- **Open Issues Mentioned:**")
        for oi in open_issues[:15]:
            md_lines.append(f"  - {oi}")

    md_lines.append("- **Turn Timeline:**")
    for t in active_turns:
        ts_short = t["timestamp"][:16] if t["timestamp"] else t["rel_path"]
        md_lines.append(f"  - `{t['id']}` ({ts_short}): {t['summary'] or t['heading']}")

    digest_content = "\n".join(md_lines) + "\n"

    if dry_run:
        return 0, json.dumps(
            {
                "ok": True,
                "dry_run": True,
                "project": project,
                "month": month,
                "digest_path": digest_path,
                "source_files": len(source_files),
                "active_turns": len(active_turns),
                "superseded_excluded": superseded_count,
                "decisions_count": len(decisions),
                "files_count": len(files_touched),
            },
            ensure_ascii=False,
        )

    lock_path = digest_path + ".lock"
    lock_fd = None
    try:
        lock_fd = acquire_lock(lock_path)
        atomic_write_text(digest_path, digest_content)
    except Exception as exc:
        return 1, json.dumps({"ok": False, "error": "compact_failed", "message": str(exc)})
    finally:
        release_lock(lock_fd, lock_path)

    rel_path = os.path.relpath(digest_path, MEMORY_ROOT_HOST).replace("\\", "/")
    index_updated = trigger_index_update(rel_path)

    return 0, json.dumps(
        {
            "ok": True,
            "action": "compacted",
            "digest_id": digest_id,
            "path": digest_path,
            "rel_path": rel_path,
            "project": project,
            "month": month,
            "source_files": len(source_files),
            "active_turns": len(active_turns),
            "superseded_excluded": superseded_count,
            "raw_logs_preserved": True,
            "index_updated": index_updated,
        },
        ensure_ascii=False,
    )


# ------------------------- Tool 7: memory_stats -------------------------


def handle_memory_stats(args: dict) -> tuple[int, str]:
    sync_mode = str(args.get("sync") or "auto").strip().lower()
    if sync_mode not in ("auto", "none", "rebuild"):
        return 1, "Error: 'sync' must be auto, none, or rebuild."
    rc, out, err = run_memsearch_raw(["--stats", "--sync", sync_mode, "--format", "json"])
    if rc != 0:
        return rc, json.dumps({"ok": False, "error": "stats_failed", "stderr": err or out})
    return 0, out


# ------------------------- MCP Tool Definitions -------------------------


MEMORY_TOOLS = [
    {
        "name": "search_memory",
        "description": (
            "Search persistent Markdown memory using the memsearch C++23 persistent binary inverted-index "
            "engine (BM25 + exponential decay + stemming/typo fallback + --file path filtering + digest deduplication)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "query": {
                    "type": "string",
                    "description": "Boolean query (AND default, OR / |, \"phrase\", -exclude). Optional when browsing by filters.",
                },
                "project": {"type": "string", "description": "Optional project slug or 'global'."},
                "tags": {
                    "type": "array",
                    "items": {"type": "string"},
                    "description": "Optional tags to require (leading '#' optional).",
                },
                "agent": {"type": "string", "description": "Optional agent filter (e.g. 'claude', 'codex', 'grok', 'neon')."},
                "file": {
                    "type": "string",
                    "description": "Optional file path fragment (e.g. 'memory_mcp.py' or 'memsearch.cpp') to find turns touching that file.",
                },
                "tier": {
                    "type": "string",
                    "enum": ["brief", "turn", "digest"],
                    "description": "Optional memory tier filter.",
                },
                "importance": {
                    "type": "string",
                    "enum": ["critical", "normal", "ephemeral"],
                    "description": "Optional importance filter.",
                },
                "active_only": {
                    "type": "boolean",
                    "description": "Exclude superseded entries (default false; superseded entries are flagged and down-ranked).",
                },
                "from_date": {"type": "string", "description": "Inclusive start date (YYYY-MM-DD)."},
                "to_date": {"type": "string", "description": "Inclusive end date (YYYY-MM-DD)."},
                "mode": {
                    "type": "string",
                    "enum": ["index", "snippet", "section"],
                    "description": "Detail level: 'index' (cached summary triage), 'snippet' (default), or 'section'.",
                },
                "context_lines": {"type": "integer", "description": "Surrounding lines in snippet mode (0..20, default 2)."},
                "limit": {"type": "integer", "description": "Max results (1..30, default 8)."},
                "max_chars": {"type": "integer", "description": "Hard output cap in chars (500..12000, default 4000)."},
                "sort": {"type": "string", "enum": ["relevance", "newest"], "description": "Ordering (default 'relevance')."},
                "sync": {
                    "type": "string",
                    "enum": ["auto", "none", "rebuild"],
                    "description": "Index sync mode: 'auto' (incremental stat sync), 'none' (pure cached snapshot), or 'rebuild'.",
                },
                "output_format": {"type": "string", "enum": ["json", "text"], "description": "Format (default 'json')."},
                "include_all": {"type": "boolean", "description": "Include templates/README docs (default false)."},
            },
        },
    },
    {
        "name": "log_memory",
        "description": (
            "Atomically append a structured per-turn Markdown memory log with an immutable Turn ID "
            "and immediately sync the memsearch binary index."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "project": {"type": "string", "description": "Lowercase kebab-case project slug or 'global'."},
                "agent": {"type": "string", "description": "Primary agent writing the turn log (e.g. 'claude', 'codex', 'grok', 'neon')."},
                "title": {"type": "string", "description": "Short descriptive turn heading."},
                "summary": {"type": "string", "description": "1-3 dense sentences capturing what was done and why."},
                "importance": {
                    "type": "string",
                    "enum": ["normal", "critical", "ephemeral"],
                    "description": "Decay resistance weight (default 'normal').",
                },
                "tags": {"type": "array", "items": {"type": "string"}, "description": "3-8 lowercase kebab-case tags."},
                "co_authors": {"type": "array", "items": {"type": "string"}, "description": "Optional collaborating agents."},
                "supersedes": {
                    "type": "array",
                    "items": {"type": "string"},
                    "description": "Optional older turn IDs replaced by this turn.",
                },
                "decisions": {"type": "array", "items": {"type": "string"}, "description": "Key decisions + brief rationale."},
                "files_changed": {"type": "array", "items": {"type": "string"}, "description": "Exact file paths changed/verified."},
                "verification": {"type": "array", "items": {"type": "string"}, "description": "Commands/tests run and results."},
                "open_issues": {"type": "array", "items": {"type": "string"}, "description": "Open blockers or caveats."},
                "next_steps": {"type": "array", "items": {"type": "string"}, "description": "Concrete next actions."},
                "standalone_slug": {
                    "type": "string",
                    "description": "Optional slug for a standalone sibling file YYYY-MM-DD_<agent>_<slug>.md.",
                },
            },
            "required": ["project", "agent", "title", "summary"],
        },
    },
    {
        "name": "get_project_brief",
        "description": (
            "Load a project's Tier 0 living MEMORY.md brief (pinned architecture invariants, paths, gotchas) "
            "plus its most recent active turns in a single low-token call."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "project": {"type": "string", "description": "Lowercase project slug or 'global'."},
                "recent_turns": {"type": "integer", "description": "Number of latest active turns to include (0..10, default 3)."},
                "max_chars": {"type": "integer", "description": "Output cap in chars (500..12000, default 5000)."},
            },
            "required": ["project"],
        },
    },
    {
        "name": "pin_memory",
        "description": (
            "Upsert (or remove) a durable critical fact in a project's Tier 0 living MEMORY.md brief "
            "by immutable pin_id, and update the memsearch binary index immediately."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "project": {"type": "string", "description": "Lowercase project slug or 'global'."},
                "pin_id": {"type": "string", "description": "Stable lowercase slug for this pinned fact."},
                "category": {
                    "type": "string",
                    "enum": PIN_CATEGORIES,
                    "description": "Brief section category (default 'Pinned Decisions').",
                },
                "title": {"type": "string", "description": "Concise title for the pinned entry."},
                "content": {"type": "string", "description": "Durable fact, invariant, command, or constraint."},
                "tags": {"type": "array", "items": {"type": "string"}, "description": "Optional tags."},
                "source_turn_id": {"type": "string", "description": "Optional provenance turn ID."},
                "remove": {"type": "boolean", "description": "Set true to unpin/remove pin_id from MEMORY.md."},
            },
            "required": ["project", "pin_id"],
        },
    },
    {
        "name": "supersede_memory",
        "description": (
            "Mark an older memory turn ID as superseded by a newer ID in the append-only "
            "_supersessions.jsonl ledger (cycle-checked, idempotent, preserves raw Markdown history)."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "old_id": {"type": "string", "description": "Older turn ID (or '<rel_path>#L<line>') being superseded."},
                "new_id": {"type": "string", "description": "Newer replacement turn ID or pin ID."},
                "reason": {"type": "string", "description": "Optional brief explanation."},
                "agent": {"type": "string", "description": "Agent recording the supersession."},
            },
            "required": ["old_id", "new_id"],
        },
    },
    {
        "name": "compact_memory",
        "description": (
            "Generate or atomically regenerate a non-destructive Tier 2 monthly digest (_DIGEST_YYYY-MM.md) "
            "for a project month without deleting or modifying any raw daily logs."
        ),
        "inputSchema": {
            "type": "object",
            "properties": {
                "project": {"type": "string", "description": "Lowercase project slug or 'global'."},
                "month": {"type": "string", "description": "Target month in YYYY-MM format (e.g. '2026-12')."},
                "include_superseded": {"type": "boolean", "description": "Include superseded turns in digest (default false)."},
                "dry_run": {"type": "boolean", "description": "Preview compaction counts without writing (default false)."},
            },
            "required": ["project", "month"],
        },
    },
    {
        "name": "memory_stats",
        "description": "Inspect memsearch persistent binary index health (files, docs, briefs, digests, superseded counts, vocab size) or force a rebuild.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "sync": {
                    "type": "string",
                    "enum": ["auto", "none", "rebuild"],
                    "description": "Index sync before reporting stats (default 'auto').",
                },
            },
        },
    },
]

TOOL_HANDLERS = {
    "search_memory": handle_search_memory,
    "log_memory": handle_log_memory,
    "get_project_brief": handle_get_project_brief,
    "pin_memory": handle_pin_memory,
    "supersede_memory": handle_supersede_memory,
    "compact_memory": handle_compact_memory,
    "memory_stats": handle_memory_stats,
}


def handle_request(req: dict) -> None:
    req_id = req.get("id")
    method = req.get("method", "")
    params = req.get("params") or {}

    if req_id is None:
        log(f"NOTIFICATION ignored: {method}")
        return

    if method == "initialize":
        proto = params.get("protocolVersion", "2024-11-05")
        send(
            {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "protocolVersion": proto,
                    "capabilities": {"tools": {}},
                    "serverInfo": {"name": "memsearch-mcp", "version": "3.0.0"},
                },
            }
        )
        return

    if method == "tools/list":
        send({"jsonrpc": "2.0", "id": req_id, "result": {"tools": MEMORY_TOOLS}})
        return

    if method == "tools/call":
        name = params.get("name")
        args = params.get("arguments") or {}
        handler = TOOL_HANDLERS.get(name)
        if handler is None:
            send(
                {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "error": {"code": -32601, "message": f"Unknown tool: {name}"},
                }
            )
            return

        code, out = handler(args)
        send(
            {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": out}],
                    "isError": code != 0,
                },
            }
        )
        return

    send(
        {
            "jsonrpc": "2.0",
            "id": req_id,
            "error": {"code": -32601, "message": f"Method not found: {method}"},
        }
    )


def main() -> None:
    log(f"memsearch-mcp v3.0.0 started (root={MEMORY_ROOT_HOST}, bin={MEMSEARCH_BIN})")
    for raw in sys.stdin:
        line = raw.strip()
        if not line:
            continue
        log(f"IN: {line[:300]}")
        try:
            req = json.loads(line)
            handle_request(req)
        except json.JSONDecodeError as exc:
            send(
                {
                    "jsonrpc": "2.0",
                    "id": None,
                    "error": {"code": -32700, "message": f"Parse error: {exc}"},
                }
            )


if __name__ == "__main__":
    main()
