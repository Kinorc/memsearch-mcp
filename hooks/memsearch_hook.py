#!/usr/bin/env python3
"""memsearch-mcp deterministic lifecycle hook (zero-dependency Python 3.10+ stdlib).

Solves the pull-only recall skip problem WITHOUT injecting noisy recall every turn:
  - SessionStart (runs ONCE per session):
      Queries the binary cache (~1ms, zero Markdown opens) for the current workspace's project.
      * 0 memories -> returns {} (literally 0 tokens injected).
      * Memories exist -> injects a compact ~80-150 token TOC manifest (pinned titles + tracked files).
  - PreToolUse (fires on file edits, checked AT MOST ONCE per file per session):
      Queries `memsearch --file <basename> --sync none --mode index --active-only --limit 3`.
      * 0 hits -> returns {} (0 tokens, completely silent).
      * Hits exist -> surfaces only the 1-3 matching index summaries for that exact file:
          - Claude Code: non-blocking `hookSpecificOutput.additionalContext`.
          - Antigravity (--mode nudge): one-shot soft nudge before the first edit of that file;
            immediately records the file as seen so the agent's retry succeeds automatically.

Always fails open (returns {} with exit code 0 on missing binary, timeout, or error).

Environment variables:
  MEMSEARCH_MEMORY_ROOT   Path to Markdown memory root (default: ~/agent-memory)
  MEMSEARCH_BIN           Path to compiled `memsearch` binary (default: <repo>/memsearch)
  MEMSEARCH_WSL_DISTRO    Optional WSL distro name on Windows (e.g. Ubuntu)
  MEMSEARCH_INDEX_DIR     Optional binary index cache dir override
  MEMSEARCH_PROJECT       Optional explicit project slug override
"""

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile

if hasattr(sys.stdin, "reconfigure"):
    sys.stdin.reconfigure(encoding="utf-8")
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8")

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MEMORY_ROOT_HOST = os.path.abspath(
    os.path.expanduser(os.environ.get("MEMSEARCH_MEMORY_ROOT", os.path.join("~", "agent-memory")))
)
MEMSEARCH_BIN = os.environ.get("MEMSEARCH_BIN", os.path.join(REPO_ROOT, "memsearch"))
WSL_DISTRO = os.environ.get("MEMSEARCH_WSL_DISTRO", "").strip()
MEMSEARCH_INDEX_DIR = os.environ.get("MEMSEARCH_INDEX_DIR", "").strip()
HOOK_TIMEOUT_SEC = float(os.environ.get("MEMSEARCH_HOOK_TIMEOUT_SEC", "4.0"))
WIN_DRIVE_RE = re.compile(r"^([A-Za-z]):[\\/](.*)$")
SLUG_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")

EDIT_TOOL_NAMES = {
    "edit",
    "write",
    "multiedit",
    "notebookedit",
    "edit_file",
    "write_file",
    "replace_file_content",
    "multi_replace_file_content",
    "write_to_file",
}


def emit(obj: dict) -> None:
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def win_to_wsl_path(path: str) -> str:
    if path.startswith("/"):
        return path
    m = WIN_DRIVE_RE.match(os.path.abspath(path))
    if not m:
        return path.replace("\\", "/")
    return f"/mnt/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


def normalize_slug(raw: str) -> str:
    s = (raw or "").strip().lower().replace(" ", "-")
    return re.sub(r"[^a-z0-9_-]", "-", s).strip("-")


def run_memsearch(extra_args: list[str]) -> tuple[int, str]:
    if not os.path.isdir(MEMORY_ROOT_HOST):
        return 1, ""
    use_wsl = (os.name == "nt") and not MEMSEARCH_BIN.lower().endswith(".exe")
    if use_wsl:
        cmd = ["wsl.exe"]
        if WSL_DISTRO:
            cmd.extend(["--distribution", WSL_DISTRO])
        cmd.extend(["--exec", win_to_wsl_path(MEMSEARCH_BIN), win_to_wsl_path(MEMORY_ROOT_HOST)])
        if MEMSEARCH_INDEX_DIR:
            cmd.extend(["--index-dir", win_to_wsl_path(MEMSEARCH_INDEX_DIR)])
    else:
        if not os.path.exists(MEMSEARCH_BIN):
            return 1, ""
        cmd = [MEMSEARCH_BIN, MEMORY_ROOT_HOST]
        if MEMSEARCH_INDEX_DIR:
            cmd.extend(["--index-dir", MEMSEARCH_INDEX_DIR])
    cmd.extend(extra_args)
    try:
        proc = subprocess.run(
            cmd,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=HOOK_TIMEOUT_SEC,
        )
        return proc.returncode, (proc.stdout or "").strip()
    except Exception:
        return 1, ""


def extract_workspace_dir(payload: dict) -> str:
    wp = payload.get("workspacePaths")
    if isinstance(wp, list) and wp and isinstance(wp[0], str):
        return wp[0]
    for key in ("cwd", "workspace_root", "project_dir"):
        val = payload.get(key)
        if isinstance(val, str) and val.strip():
            return val.strip()
    return os.getcwd()


def resolve_project_slug(workspace_dir: str) -> str:
    # 1. Explicit env override
    env_proj = normalize_slug(os.environ.get("MEMSEARCH_PROJECT", ""))
    if env_proj and SLUG_RE.match(env_proj):
        return env_proj

    # 2. Checked-in `.memsearch-project` file in workspace root (or ancestors)
    cur = os.path.abspath(workspace_dir) if workspace_dir else ""
    for _ in range(5):
        if not cur or not os.path.isdir(cur):
            break
        marker = os.path.join(cur, ".memsearch-project")
        if os.path.isfile(marker):
            try:
                with open(marker, "r", encoding="utf-8") as f:
                    first = normalize_slug(f.readline())
                if first and SLUG_RE.match(first):
                    return first
            except OSError:
                pass
        parent = os.path.dirname(cur)
        if parent == cur:
            break
        cur = parent

    # 3. Workspace folder basename (matches slug OR MEMORY.md aliases via memsearch)
    if workspace_dir:
        base = normalize_slug(os.path.basename(os.path.normpath(workspace_dir)))
        if base and SLUG_RE.match(base):
            return base
    return ""


def get_session_state_path(payload: dict) -> str:
    session_id = str(
        payload.get("conversationId")
        or payload.get("session_id")
        or payload.get("sessionId")
        or "default"
    )
    safe_id = hashlib.sha256(session_id.encode("utf-8")).hexdigest()[:16]
    artifact_dir = payload.get("artifactDirectoryPath")
    if isinstance(artifact_dir, str) and artifact_dir.strip():
        state_dir = os.path.join(artifact_dir, "scratch")
    else:
        state_dir = os.path.join(tempfile.gettempdir(), "memsearch-hooks")
    os.makedirs(state_dir, exist_ok=True)
    return os.path.join(state_dir, f"seen_{safe_id}.json")


def load_seen_state(path: str) -> set[str]:
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
        if isinstance(data, list):
            return {str(x) for x in data}
    except Exception:
        pass
    return set()


def save_seen_state(path: str, seen: set[str]) -> None:
    try:
        tmp = f"{path}.tmp.{os.getpid()}"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(sorted(seen), f)
        os.replace(tmp, path)
    except Exception:
        pass


def extract_tool_info(payload: dict) -> tuple[str, dict]:
    # Antigravity format: {"toolCall": {"name": "...", "args": {...}}}
    tc = payload.get("toolCall")
    if isinstance(tc, dict):
        name = str(tc.get("name") or "").strip().lower()
        args = tc.get("args") if isinstance(tc.get("args"), dict) else {}
        return name, args
    # Claude Code format: {"tool_name": "Edit", "tool_input": {"file_path": "..."}}
    name = str(payload.get("tool_name") or payload.get("toolName") or "").strip().lower()
    args = payload.get("tool_input") or payload.get("toolInput") or {}
    if not isinstance(args, dict):
        args = {}
    return name, args


def extract_target_file(args: dict) -> str:
    for key in ("Path", "path", "file_path", "filePath", "TargetFile", "target_file", "filename"):
        val = args.get(key)
        if isinstance(val, str) and val.strip():
            return val.strip()
    return ""


def handle_session_start(payload: dict, client: str, max_chars: int) -> dict:
    workspace_dir = extract_workspace_dir(payload)
    project = resolve_project_slug(workspace_dir)
    if not project:
        return {}

    rc, out = run_memsearch(
        [
            "--manifest",
            "--project",
            project,
            "--sync",
            "none",
            "--format",
            "json",
            "--max-chars",
            str(max_chars),
        ]
    )
    if rc != 0 or not out:
        return {}
    try:
        data = json.loads(out)
    except json.JSONDecodeError:
        return {}

    if not data.get("has_memory"):
        return {}

    manifest_text = str(data.get("manifest_text") or "").strip()
    if not manifest_text:
        return {}

    if client == "antigravity":
        return {"injectSteps": [{"systemMessage": {"systemMessage": manifest_text}}]}
    if client == "claude":
        return {
            "hookSpecificOutput": {
                "hookEventName": "SessionStart",
                "additionalContext": manifest_text,
            }
        }
    return {"additionalContext": manifest_text}


def handle_pre_tool_use(payload: dict, client: str, mode: str, max_chars: int) -> dict:
    tool_name, tool_args = extract_tool_info(payload)
    if tool_name not in EDIT_TOOL_NAMES:
        return {}

    target_path = extract_target_file(tool_args)
    if not target_path:
        return {}

    norm_path = target_path.replace("\\", "/")
    basename = os.path.basename(norm_path)
    if not basename or basename.startswith("."):
        return {}

    # Ignore edits inside the memory store itself!
    try:
        abs_target = os.path.abspath(target_path)
        if os.path.commonpath([abs_target, MEMORY_ROOT_HOST]) == MEMORY_ROOT_HOST:
            return {}
    except ValueError:
        pass

    state_path = get_session_state_path(payload)
    seen = load_seen_state(state_path)
    dedup_key = basename.lower()
    if dedup_key in seen:
        return {}

    workspace_dir = extract_workspace_dir(payload)
    project = resolve_project_slug(workspace_dir)

    args = [
        "--file",
        basename,
        "--sync",
        "none",
        "--mode",
        "index",
        "--active-only",
        "--limit",
        "3",
        "--max-chars",
        "3000",
        "--format",
        "json",
    ]
    if project:
        args.extend(["--project", project])

    rc, out = run_memsearch(args)
    # Mark checked regardless of hit/miss so we never repeat lookup for this file in this session
    seen.add(dedup_key)
    save_seen_state(state_path, seen)

    if rc != 0 or not out:
        return {}
    try:
        data = json.loads(out)
    except json.JSONDecodeError:
        return {}

    results = data.get("results") or []
    if not results:
        return {}

    lines = [f"[memsearch] {len(results)} active memory hit(s) for `{basename}`:"]
    for r in results[:3]:
        rid = r.get("id", "")
        dt = r.get("date", "")
        heading = r.get("heading", "")
        summary = r.get("summary", "")
        line = f"- [{dt}] {heading} (id: {rid})"
        if summary:
            short_sum = summary if len(summary) <= 140 else summary[:137] + "..."
            line += f": {short_sum}"
        lines.append(line)
    lines.append(f'Tip: call search_memory(file="{basename}", mode="snippet") if you need full context.')
    notice = "\n".join(lines)
    if len(notice) > max_chars:
        notice = notice[: max(120, max_chars - 3)] + "..."

    if client == "claude":
        return {
            "hookSpecificOutput": {
                "hookEventName": "PreToolUse",
                "additionalContext": notice,
            }
        }
    if client == "antigravity":
        if mode == "nudge":
            return {
                "decision": "deny",
                "reason": notice + "\n(One-shot memory check — this file is now marked reviewed; retry your edit immediately if these notes don't change your plan.)",
            }
        return {"decision": "allow"}
    return {"additionalContext": notice}


def main() -> None:
    global MEMORY_ROOT_HOST, MEMSEARCH_BIN, WSL_DISTRO
    parser = argparse.ArgumentParser(description="memsearch-mcp deterministic lifecycle hook")
    parser.add_argument("--client", choices=["antigravity", "claude", "generic"], default="claude")
    parser.add_argument("--event", choices=["SessionStart", "PreToolUse"], required=True)
    parser.add_argument(
        "--mode",
        choices=["context", "nudge"],
        default="context",
        help="For Antigravity PreToolUse: 'nudge' performs a one-shot soft gate on first edit of a file with hits.",
    )
    parser.add_argument("--max-chars", type=int, default=750)
    parser.add_argument("--memory-root", default="", help="Override MEMSEARCH_MEMORY_ROOT.")
    parser.add_argument("--bin", dest="bin_path", default="", help="Override MEMSEARCH_BIN.")
    parser.add_argument("--wsl-distro", default="", help="Override MEMSEARCH_WSL_DISTRO (Windows+WSL2).")
    args = parser.parse_args()

    if args.memory_root:
        MEMORY_ROOT_HOST = os.path.abspath(os.path.expanduser(args.memory_root))
    if args.bin_path:
        MEMSEARCH_BIN = args.bin_path
    if args.wsl_distro:
        WSL_DISTRO = args.wsl_distro.strip()

    try:
        raw = sys.stdin.read().strip()
        payload = json.loads(raw) if raw else {}
        if not isinstance(payload, dict):
            payload = {}
    except Exception:
        emit({})
        return

    try:
        if args.event == "SessionStart":
            res = handle_session_start(payload, args.client, max(200, min(2000, args.max_chars)))
        else:
            res = handle_pre_tool_use(payload, args.client, args.mode, max(200, min(2000, args.max_chars)))
        emit(res)
    except Exception:
        # Always fail open so hooks never block user work
        emit({})


if __name__ == "__main__":
    main()
