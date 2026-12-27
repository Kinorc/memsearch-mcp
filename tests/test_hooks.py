#!/usr/bin/env python3
"""End-to-end tests for hooks/memsearch_hook.py (Antigravity + Claude Code lifecycle hooks)."""

import json
import os
import subprocess
import sys
import tempfile

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOOK = os.path.join(REPO_ROOT, "hooks", "memsearch_hook.py")
SERVER = os.path.join(REPO_ROOT, "mcp", "memory_mcp.py")
BIN_HOST = os.environ.get("MEMSEARCH_BIN", os.path.join(REPO_ROOT, "memsearch"))


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        print(f"FAIL: {msg}", file=sys.stderr)
        sys.exit(1)
    print(f"PASS: {msg}")


def run_hook(args: list[str], payload: dict, env_overrides: dict[str, str]) -> dict:
    env = os.environ.copy()
    env.update(env_overrides)
    p = subprocess.run(
        [sys.executable, "-u", HOOK, *args],
        input=json.dumps(payload),
        capture_output=True,
        text=True,
        encoding="utf-8",
        env=env,
        timeout=15,
    )
    assert_true(p.returncode == 0, f"Hook exited 0 (args={args}, stderr={p.stderr.strip()})")
    return json.loads(p.stdout.strip())


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="memsearch_hook_test_") as tmp:
        mem_root = os.path.join(tmp, "memory")
        idx_dir = os.path.join(tmp, "cache")
        ws_populated = os.path.join(tmp, "my-app-repo")
        ws_empty = os.path.join(tmp, "brand-new-empty-repo")
        artifact_dir = os.path.join(tmp, "artifacts")
        os.makedirs(mem_root, exist_ok=True)
        os.makedirs(idx_dir, exist_ok=True)
        os.makedirs(ws_populated, exist_ok=True)
        os.makedirs(ws_empty, exist_ok=True)
        os.makedirs(artifact_dir, exist_ok=True)

        env = {
            "MEMSEARCH_MEMORY_ROOT": mem_root,
            "MEMSEARCH_BIN": BIN_HOST,
            "MEMSEARCH_INDEX_DIR": idx_dir,
        }

        # Seed a project "my-app" with alias "my-app-repo" and a turn touching src/auth.py
        seed_reqs = [
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "tools/call",
                "params": {
                    "name": "pin_memory",
                    "arguments": {
                        "project": "my-app",
                        "pin_id": "auth-lock",
                        "category": "Active Gotchas",
                        "title": "Single-Flight Token Refresh",
                        "content": "Always hold single-flight lock in src/auth.py before refreshing tokens.",
                        "aliases": ["my-app-repo"],
                    },
                },
            },
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "tools/call",
                "params": {
                    "name": "log_memory",
                    "arguments": {
                        "project": "my-app",
                        "agent": "claude",
                        "title": "Fix race condition in token refresh",
                        "summary": "Added mutex guard in src/auth.py to stop duplicate 401 refresh storms.",
                        "files_changed": ["src/auth.py — added refresh mutex."],
                    },
                },
            },
        ]
        env_mcp = os.environ.copy()
        env_mcp.update(env)
        p = subprocess.run(
            [sys.executable, "-u", SERVER],
            input="\n".join(json.dumps(r) for r in seed_reqs) + "\n",
            capture_output=True,
            text=True,
            encoding="utf-8",
            env=env_mcp,
            timeout=30,
        )
        assert_true(p.returncode == 0, "Seeded memory store for hook tests")

        # 1. SessionStart on empty workspace -> 0 tokens ({}) for both Antigravity and Claude Code
        out_empty_ag = run_hook(
            ["--client", "antigravity", "--event", "SessionStart"],
            {"conversationId": "conv-1", "workspacePaths": [ws_empty], "artifactDirectoryPath": artifact_dir},
            env,
        )
        assert_true(out_empty_ag == {}, f"Antigravity SessionStart silent on empty project: {out_empty_ag}")

        out_empty_cl = run_hook(
            ["--client", "claude", "--event", "SessionStart"],
            {"session_id": "sess-1", "cwd": ws_empty},
            env,
        )
        assert_true(out_empty_cl == {}, f"Claude SessionStart silent on empty project: {out_empty_cl}")

        # 2. SessionStart on populated workspace (resolved via alias my-app-repo -> my-app!)
        out_ag = run_hook(
            ["--client", "antigravity", "--event", "SessionStart"],
            {"conversationId": "conv-2", "workspacePaths": [ws_populated], "artifactDirectoryPath": artifact_dir},
            env,
        )
        msg_ag = out_ag["injectSteps"][0]["systemMessage"]["systemMessage"]
        assert_true("Single-Flight Token Refresh" in msg_ag and "auth.py" in msg_ag, f"Antigravity SessionStart emitted compact manifest: {msg_ag}")

        out_cl = run_hook(
            ["--client", "claude", "--event", "SessionStart"],
            {"session_id": "sess-2", "cwd": ws_populated},
            env,
        )
        msg_cl = out_cl["hookSpecificOutput"]["additionalContext"]
        assert_true("Single-Flight Token Refresh" in msg_cl and "auth.py" in msg_cl, "Claude SessionStart emitted compact manifest")

        # 3. Claude Code PreToolUse: 0 tokens on untouched file, hit on src/auth.py, silent on 2nd edit in same session
        cl_miss = run_hook(
            ["--client", "claude", "--event", "PreToolUse"],
            {"session_id": "sess-2", "cwd": ws_populated, "tool_name": "Edit", "tool_input": {"file_path": os.path.join(ws_populated, "src", "unrelated.py")}},
            env,
        )
        assert_true(cl_miss == {}, "Claude PreToolUse 0 tokens on file with no memory hits")

        cl_hit1 = run_hook(
            ["--client", "claude", "--event", "PreToolUse"],
            {"session_id": "sess-2", "cwd": ws_populated, "tool_name": "Edit", "tool_input": {"file_path": os.path.join(ws_populated, "src", "auth.py")}},
            env,
        )
        assert_true("Fix race condition in token refresh" in cl_hit1["hookSpecificOutput"]["additionalContext"], "Claude PreToolUse surfaced matching hit non-blockingly")

        cl_hit2 = run_hook(
            ["--client", "claude", "--event", "PreToolUse"],
            {"session_id": "sess-2", "cwd": ws_populated, "tool_name": "Edit", "tool_input": {"file_path": os.path.join(ws_populated, "src", "auth.py")}},
            env,
        )
        assert_true(cl_hit2 == {}, "Claude PreToolUse deduplicated 2nd edit of same file in session (0 tokens)")

        # 4. Antigravity PreToolUse (--mode nudge): one-shot nudge on first edit, allowed on immediate retry!
        ag_nudge1 = run_hook(
            ["--client", "antigravity", "--event", "PreToolUse", "--mode", "nudge"],
            {
                "conversationId": "conv-2",
                "workspacePaths": [ws_populated],
                "artifactDirectoryPath": artifact_dir,
                "toolCall": {"name": "edit_file", "args": {"Path": os.path.join(ws_populated, "src", "auth.py")}},
            },
            env,
        )
        assert_true(ag_nudge1.get("decision") == "deny" and "Single-Flight Token Refresh" in ag_nudge1.get("reason", ""), "Antigravity PreToolUse one-shot nudge triggered on first edit")

        ag_nudge2 = run_hook(
            ["--client", "antigravity", "--event", "PreToolUse", "--mode", "nudge"],
            {
                "conversationId": "conv-2",
                "workspacePaths": [ws_populated],
                "artifactDirectoryPath": artifact_dir,
                "toolCall": {"name": "edit_file", "args": {"Path": os.path.join(ws_populated, "src", "auth.py")}},
            },
            env,
        )
        assert_true(ag_nudge2 == {}, "Antigravity PreToolUse allowed immediate retry (no loop)")

        # 5. Editing files inside memory store itself is ALWAYS ignored
        ag_mem_edit = run_hook(
            ["--client", "antigravity", "--event", "PreToolUse", "--mode", "nudge"],
            {
                "conversationId": "conv-3",
                "workspacePaths": [ws_populated],
                "artifactDirectoryPath": artifact_dir,
                "toolCall": {"name": "edit_file", "args": {"Path": os.path.join(mem_root, "projects", "my-app", "MEMORY.md")}},
            },
            env,
        )
        assert_true(ag_mem_edit == {}, "Hook ignores edits inside the memory store itself")

    print("\nALL LIFECYCLE HOOK TESTS PASSED!")


if __name__ == "__main__":
    main()
