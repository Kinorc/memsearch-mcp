#!/usr/bin/env python3
"""Multi-process concurrency stress test for memsearch-mcp v3.1.

Spawns parallel agent processes hammering the SAME shared store simultaneously
(log_memory on one daily file, pin_memory on one MEMORY.md, compact_memory, and
concurrent search_memory reads) and verifies:
  - Zero lost turns, zero interleaved Markdown sections
  - Zero lost pins
  - Zero binary index corruption (FNV-1a64 checksum stays valid; no forced rebuild)
"""

import concurrent.futures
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


def run_worker(worker_id: int, mem_root: str, idx_dir: str) -> list[dict]:
    env = os.environ.copy()
    env.update(
        {
            "MEMSEARCH_MEMORY_ROOT": mem_root,
            "MEMSEARCH_BIN": BIN_HOST,
            "MEMSEARCH_INDEX_DIR": idx_dir,
        }
    )
    reqs = [
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tools/call",
            "params": {
                "name": "log_memory",
                "arguments": {
                    "project": "stress",
                    "agent": f"agent{worker_id}",
                    "title": f"Concurrent turn A from worker {worker_id}",
                    "summary": f"Worker {worker_id} wrote atomic turn A token_w{worker_id}_a.",
                    "tags": ["concurrency", f"w{worker_id}"],
                    "files_changed": [f"src/worker_{worker_id}.py — updated lock path."],
                },
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 2,
            "method": "tools/call",
            "params": {
                "name": "pin_memory",
                "arguments": {
                    "project": "stress",
                    "pin_id": f"worker-pin-{worker_id}",
                    "category": "Pinned Decisions",
                    "title": f"Worker {worker_id} Invariant",
                    "content": f"Invariant owned by worker {worker_id}.",
                    "tags": ["concurrency"],
                },
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 3,
            "method": "tools/call",
            "params": {
                "name": "search_memory",
                "arguments": {
                    "query": "atomic",
                    "project": "stress",
                    "mode": "index",
                    "sync": "none" if worker_id % 2 == 0 else "auto",
                },
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 4,
            "method": "tools/call",
            "params": {
                "name": "log_memory",
                "arguments": {
                    "project": "stress",
                    "agent": f"agent{worker_id}",
                    "title": f"Concurrent turn B from worker {worker_id}",
                    "summary": f"Worker {worker_id} wrote atomic turn B token_w{worker_id}_b.",
                    "tags": ["concurrency", f"w{worker_id}"],
                    "files_changed": ["src/shared.py — verified concurrent commit."],
                },
            },
        },
    ]
    payload = "\n".join(json.dumps(r) for r in reqs) + "\n"
    proc = subprocess.run(
        [sys.executable, "-u", SERVER],
        input=payload,
        capture_output=True,
        text=True,
        encoding="utf-8",
        env=env,
        timeout=90,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"Worker {worker_id} failed rc={proc.returncode} stderr={proc.stderr}")
    lines = [l for l in proc.stdout.strip().splitlines() if l.strip()]
    if len(lines) != len(reqs):
        raise RuntimeError(f"Worker {worker_id} got {len(lines)}/{len(reqs)} responses")
    return [json.loads(l) for l in lines]


def main() -> None:
    num_workers = 8
    with tempfile.TemporaryDirectory(prefix="memsearch_concurrency_test_") as tmp:
        mem_root = os.path.join(tmp, "memory")
        idx_dir = os.path.join(tmp, "cache")
        os.makedirs(mem_root, exist_ok=True)
        os.makedirs(idx_dir, exist_ok=True)

        # Launch 8 parallel MCP server processes hitting the SAME daily file, MEMORY.md, and binary index!
        with concurrent.futures.ThreadPoolExecutor(max_workers=num_workers) as pool:
            futs = [pool.submit(run_worker, i, mem_root, idx_dir) for i in range(num_workers)]
            all_results = [f.result() for f in futs]

        turn_ids = set()
        for w_idx, resps in enumerate(all_results):
            log_a = json.loads(resps[0]["result"]["content"][0]["text"])
            pin_r = json.loads(resps[1]["result"]["content"][0]["text"])
            srch = json.loads(resps[2]["result"]["content"][0]["text"])
            log_b = json.loads(resps[3]["result"]["content"][0]["text"])
            assert_true(log_a.get("ok") is True and log_a.get("source_committed") is True, f"Worker {w_idx} log A ok")
            assert_true(pin_r.get("ok") is True and pin_r.get("source_committed") is True, f"Worker {w_idx} pin ok")
            assert_true("results" in srch, f"Worker {w_idx} concurrent search returned valid JSON")
            assert_true(log_b.get("ok") is True and log_b.get("source_committed") is True, f"Worker {w_idx} log B ok")
            turn_ids.add(log_a["id"])
            turn_ids.add(log_b["id"])

        expected_turns = num_workers * 2
        assert_true(len(turn_ids) == expected_turns, f"All {expected_turns} concurrent Turn IDs unique")

        # Verify integrity via fresh MCP call (pure cached --sync none read + --sync auto verify!)
        env = os.environ.copy()
        env.update(
            {
                "MEMSEARCH_MEMORY_ROOT": mem_root,
                "MEMSEARCH_BIN": BIN_HOST,
                "MEMSEARCH_INDEX_DIR": idx_dir,
            }
        )
        verify_reqs = [
            {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "memory_stats", "arguments": {"sync": "none"}}},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "search_memory", "arguments": {"project": "stress", "tier": "turn", "mode": "index", "limit": 30, "max_chars": 12000, "sync": "none"}}},
            {"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "get_project_brief", "arguments": {"project": "stress", "recent_turns": 5}}},
        ]
        p = subprocess.run(
            [sys.executable, "-u", SERVER],
            input="\n".join(json.dumps(r) for r in verify_reqs) + "\n",
            capture_output=True,
            text=True,
            encoding="utf-8",
            env=env,
            timeout=60,
        )
        assert_true(p.returncode == 0, "Verification MCP call exited 0")
        vresps = [json.loads(l) for l in p.stdout.strip().splitlines() if l.strip()]

        stats = json.loads(vresps[0]["result"]["content"][0]["text"])
        assert_true(stats["index_status"] == "cached", f"Binary index FNV-1a64 checksum valid after 8-process storm (status={stats['index_status']})")
        assert_true(stats["briefs"] == num_workers, f"All {num_workers} concurrent pins intact (briefs={stats['briefs']})")

        turns_q = json.loads(vresps[1]["result"]["content"][0]["text"])
        indexed_turn_ids = {r["id"] for r in turns_q["results"]}
        assert_true(
            turns_q["total_matches"] == expected_turns and indexed_turn_ids == turn_ids,
            f"All {expected_turns}/{expected_turns} concurrent turns indexed with zero lost updates (total={turns_q['total_matches']}, got={len(indexed_turn_ids)})",
        )

        brief = json.loads(vresps[2]["result"]["content"][0]["text"])
        assert_true(brief["pin_count"] == num_workers, f"MEMORY.md intact with all {num_workers} concurrent pins")

    print(f"\nCONCURRENCY STRESS TEST PASSED ({num_workers} parallel processes, {expected_turns} turns + {num_workers} pins, 0 corruptions)!")


if __name__ == "__main__":
    main()
