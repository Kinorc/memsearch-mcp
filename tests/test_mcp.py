#!/usr/bin/env python3
"""Portable end-to-end JSON-RPC test suite for mcp/memory_mcp.py (all 7 tools)."""

import json
import os
import subprocess
import sys
import tempfile

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER = os.path.join(REPO_ROOT, "mcp", "memory_mcp.py")
BIN_HOST = os.environ.get("MEMSEARCH_BIN", os.path.join(REPO_ROOT, "memsearch"))


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        print(f"FAIL: {msg}", file=sys.stderr)
        sys.exit(1)
    print(f"PASS: {msg}")


def run_mcp(requests: list[dict], env_overrides: dict[str, str]) -> list[dict]:
    env = os.environ.copy()
    env.update(env_overrides)
    payload = "\n".join(json.dumps(r) for r in requests) + "\n"
    p = subprocess.run(
        [sys.executable, "-u", SERVER],
        input=payload,
        capture_output=True,
        text=True,
        encoding="utf-8",
        env=env,
        timeout=60,
    )
    assert_true(p.returncode == 0, f"MCP server exited 0 (stderr={p.stderr.strip()})")
    lines = [l for l in p.stdout.strip().splitlines() if l.strip()]
    resps = [json.loads(l) for l in lines]
    assert_true(len(resps) == len(requests), f"Got {len(resps)}/{len(requests)} JSON-RPC responses")
    return resps


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="memsearch_mcp_test_") as tmp:
        mem_root = os.path.join(tmp, "memory")
        idx_dir = os.path.join(tmp, "cache")
        os.makedirs(mem_root, exist_ok=True)
        os.makedirs(idx_dir, exist_ok=True)

        env = {
            "MEMSEARCH_MEMORY_ROOT": mem_root,
            "MEMSEARCH_BIN": BIN_HOST,
            "MEMSEARCH_INDEX_DIR": idx_dir,
        }

        # 1. Initialize & tools/list
        r_init = run_mcp(
            [
                {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2024-11-05"}},
                {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}},
                {"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "search_memory", "arguments": {"project": "../escape"}}},
            ],
            env,
        )
        assert_true(r_init[0]["result"]["serverInfo"]["name"] == "memsearch-mcp", "serverInfo name ok")
        tool_names = [t["name"] for t in r_init[1]["result"]["tools"]]
        assert_true(
            tool_names
            == [
                "search_memory",
                "log_memory",
                "get_project_brief",
                "pin_memory",
                "supersede_memory",
                "compact_memory",
                "memory_stats",
            ],
            f"All 7 tools registered: {tool_names}",
        )
        assert_true(r_init[2]["result"]["isError"] is True, "Path traversal slug rejected")

        # 2. Log 2 turns
        r_logs = run_mcp(
            [
                {
                    "jsonrpc": "2.0",
                    "id": 1,
                    "method": "tools/call",
                    "params": {
                        "name": "log_memory",
                        "arguments": {
                            "project": "demo",
                            "agent": "codex",
                            "title": "Initial naive caching strategy",
                            "summary": "Used unbounded dict cache in src/cache.py without TTL.",
                            "importance": "normal",
                            "tags": ["cache", "v1"],
                            "decisions": ["Prototype dictionary cache first."],
                            "files_changed": ["src/cache.py — added dict cache."],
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
                            "project": "demo",
                            "agent": "claude",
                            "title": "Upgrade to bounded LRU cache with TTL",
                            "summary": "Replaced dict cache with bounded LRU + TTL in src/cache.py.",
                            "importance": "critical",
                            "tags": ["cache", "lru", "v2"],
                            "decisions": ["Switch to bounded LRU cache with 10m TTL."],
                            "files_changed": ["src/cache.py — implemented LRU + TTL."],
                        },
                    },
                },
            ],
            env,
        )
        log1 = json.loads(r_logs[0]["result"]["content"][0]["text"])
        log2 = json.loads(r_logs[1]["result"]["content"][0]["text"])
        assert_true(log1["ok"] and log1["index_updated"] and log1["id"].startswith("demo-"), f"Turn 1 logged: {log1['id']}")
        assert_true(log2["ok"] and log2["index_updated"] and log2["id"] != log1["id"], f"Turn 2 logged: {log2['id']}")

        ym = log1["timestamp"][:7]

        # 3. Supersede (record + idempotent retry + cycle rejection), pin (create + upsert),
        #    get_project_brief, compact_memory, search_memory (--file + --sync none), memory_stats
        r_ops = run_mcp(
            [
                {
                    "jsonrpc": "2.0",
                    "id": 1,
                    "method": "tools/call",
                    "params": {
                        "name": "supersede_memory",
                        "arguments": {"old_id": log1["id"], "new_id": log2["id"], "reason": "LRU replaced dict", "agent": "claude"},
                    },
                },
                {
                    "jsonrpc": "2.0",
                    "id": 2,
                    "method": "tools/call",
                    "params": {
                        "name": "supersede_memory",
                        "arguments": {"old_id": log1["id"], "new_id": log2["id"], "reason": "idempotent retry"},
                    },
                },
                {
                    "jsonrpc": "2.0",
                    "id": 3,
                    "method": "tools/call",
                    "params": {
                        "name": "supersede_memory",
                        "arguments": {"old_id": log2["id"], "new_id": log1["id"], "reason": "cycle"},
                    },
                },
                {
                    "jsonrpc": "2.0",
                    "id": 4,
                    "method": "tools/call",
                    "params": {
                        "name": "pin_memory",
                        "arguments": {
                            "project": "demo",
                            "pin_id": "cache-policy",
                            "category": "Architecture & Invariants",
                            "title": "Bounded LRU Cache Policy",
                            "content": "Use bounded LRU with 5m TTL in src/cache.py.",
                            "tags": ["cache", "lru"],
                            "source_turn_id": log2["id"],
                        },
                    },
                },
                {
                    "jsonrpc": "2.0",
                    "id": 5,
                    "method": "tools/call",
                    "params": {
                        "name": "pin_memory",
                        "arguments": {
                            "project": "demo",
                            "pin_id": "cache-policy",
                            "category": "Architecture & Invariants",
                            "title": "Bounded LRU Cache Policy",
                            "content": "Use bounded LRU with 10m TTL in src/cache.py.",
                            "tags": ["cache", "lru"],
                            "source_turn_id": log2["id"],
                        },
                    },
                },
                {
                    "jsonrpc": "2.0",
                    "id": 6,
                    "method": "tools/call",
                    "params": {"name": "get_project_brief", "arguments": {"project": "demo", "recent_turns": 3}},
                },
                {
                    "jsonrpc": "2.0",
                    "id": 7,
                    "method": "tools/call",
                    "params": {"name": "compact_memory", "arguments": {"project": "demo", "month": ym}},
                },
                {
                    "jsonrpc": "2.0",
                    "id": 8,
                    "method": "tools/call",
                    "params": {
                        "name": "search_memory",
                        "arguments": {"file": "cache.py", "active_only": True, "mode": "index", "sync": "none"},
                    },
                },
                {
                    "jsonrpc": "2.0",
                    "id": 9,
                    "method": "tools/call",
                    "params": {"name": "memory_stats", "arguments": {"sync": "none"}},
                },
            ],
            env,
        )

        assert_true(json.loads(r_ops[0]["result"]["content"][0]["text"])["status"] == "recorded", "supersede_memory recorded")
        assert_true(json.loads(r_ops[1]["result"]["content"][0]["text"])["status"] == "already_exists", "supersede_memory idempotent")
        assert_true(r_ops[2]["result"]["isError"] is True and "cycle_detected" in r_ops[2]["result"]["content"][0]["text"], "supersede_memory rejected cycle")

        pin1 = json.loads(r_ops[3]["result"]["content"][0]["text"])
        pin2 = json.loads(r_ops[4]["result"]["content"][0]["text"])
        assert_true(pin1["action"] == "created" and pin2["action"] == "updated" and pin2["total_pins"] == 1, "pin_memory upserted cleanly")

        brief = json.loads(r_ops[5]["result"]["content"][0]["text"])
        assert_true(brief["has_brief"] and brief["pin_count"] == 1 and "10m TTL" in brief["brief_markdown"], "get_project_brief returned upserted MEMORY.md")
        assert_true(len(brief["recent_turns"]) == 1 and brief["recent_turns"][0]["id"] == log2["id"], "get_project_brief returned active turn")

        comp = json.loads(r_ops[6]["result"]["content"][0]["text"])
        assert_true(comp["ok"] and comp["active_turns"] == 1 and comp["superseded_excluded"] == 1 and comp["raw_logs_preserved"], "compact_memory non-destructive rollup ok")

        fq = json.loads(r_ops[7]["result"]["content"][0]["text"])
        assert_true(fq["index_status"] == "cached" and fq["total_matches"] >= 1, "--file cached search passed")
        assert_true(all(r["id"] != log1["id"] for r in fq["results"]), "active_only hid superseded turn")

        st = json.loads(r_ops[8]["result"]["content"][0]["text"])
        assert_true(st["briefs"] == 1 and st["digests"] == 1 and st["superseded_docs"] == 1, f"memory_stats exact: {st}")

    print("\nALL MCP 7-TOOL E2E TESTS PASSED!")


if __name__ == "__main__":
    main()
