#!/usr/bin/env python3
"""Portable test suite for the memsearch v3.1 C++23 binary inverted-index engine.

Runs cleanly on Linux, macOS, GitHub Actions CI, and Windows + WSL2.
"""

import json
import os
import re
import subprocess
import sys
import tempfile

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN_HOST = os.environ.get("MEMSEARCH_BIN", os.path.join(REPO_ROOT, "memsearch"))
WSL_DISTRO = os.environ.get("MEMSEARCH_WSL_DISTRO", "").strip()
USE_WSL = (os.name == "nt") and not BIN_HOST.lower().endswith(".exe")
WIN_DRIVE_RE = re.compile(r"^([A-Za-z]):[\\/](.*)$")


def to_exec_path(path: str) -> str:
    if not USE_WSL or path.startswith("/"):
        return path
    m = WIN_DRIVE_RE.match(os.path.abspath(path))
    if not m:
        return path.replace("\\", "/")
    return f"/mnt/{m.group(1).lower()}/{m.group(2).replace(chr(92), '/')}"


def run_ms(root_host: str, idx_host: str, *args: str) -> tuple[int, str, str]:
    if USE_WSL:
        cmd = ["wsl.exe"]
        if WSL_DISTRO:
            cmd.extend(["--distribution", WSL_DISTRO])
        cmd.extend(["--exec", to_exec_path(BIN_HOST), to_exec_path(root_host), "--index-dir", to_exec_path(idx_host), *args])
    else:
        cmd = [BIN_HOST, root_host, "--index-dir", idx_host, *args]
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", timeout=30)
    return p.returncode, p.stdout, p.stderr


def assert_true(cond: bool, msg: str) -> None:
    if not cond:
        print(f"FAIL: {msg}", file=sys.stderr)
        sys.exit(1)
    print(f"PASS: {msg}")


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="memsearch_engine_test_") as tmp:
        base = os.path.join(tmp, "memory")
        idx_dir = os.path.join(tmp, "cache")
        os.makedirs(os.path.join(base, "projects", "alpha", "2026", "01"), exist_ok=True)
        os.makedirs(os.path.join(base, "projects", "alpha", "2026", "12"), exist_ok=True)
        os.makedirs(os.path.join(base, "projects", "beta", "2026", "12"), exist_ok=True)
        os.makedirs(os.path.join(base, "global", "2026", "11"), exist_ok=True)

        # Tier 0 brief with alias
        with open(os.path.join(base, "projects", "alpha", "MEMORY.md"), "w", encoding="utf-8") as f:
            f.write(
                "---\nproject: alpha\naliases: [alpha-repo, alpha_alias]\ntier: brief\nupdated: 2026-12-26\n---\n\n"
                "# alpha — Living Memory Brief\n\n"
                "## [PINNED] Core Architecture Invariants\n\n"
                "- **ID:** pin-alpha-arch\n"
                "- **Importance:** critical\n"
                "- **Tags:** #architecture #auth\n"
                "- **Summary:** Token refresh uses a single-flight mutex in `src/auth/client.ts` and builds via `Makefile`.\n"
            )

        # Old turn (Jan 2026) — superseded by Dec 2026 turn; mentions oauth.py for anchored --file negative check
        with open(os.path.join(base, "projects", "alpha", "2026", "01", "2026-01-10.md"), "w", encoding="utf-8") as f:
            f.write(
                "---\ndate: 2026-01-10\nproject: alpha\n---\n\n"
                "## [09:00] (codex) Prototype naive auth retry loop\n\n"
                "- **ID:** alpha-20260110-0900-old1\n"
                "- **Timestamp:** 2026-01-10T09:00:00+00:00\n"
                "- **Agent:** codex\n"
                "- **Importance:** normal\n"
                "- **Tags:** #auth #retry\n"
                "- **Summary:** Tried naive retry loop for auth refresh without locking.\n"
                "- **Files Changed:**\n"
                "  - `src/auth/client.ts` — added naive retry loop.\n"
                "  - `src/oauth.py` — legacy token helper.\n"
            )

        # Recent active critical turn (Dec 2026) — stemming, dash/underscore, --file, camelCase, C++, supersedes
        with open(os.path.join(base, "projects", "alpha", "2026", "12", "2026-12-26.md"), "w", encoding="utf-8") as f:
            f.write(
                "---\ndate: 2026-12-26\nproject: alpha\n---\n\n"
                "## [14:00] (assistant) Single-flight mutex compiled cleanly for agent_hub\n\n"
                "- **ID:** alpha-20261226-1400-new2\n"
                "- **Timestamp:** 2026-12-26T14:00:00+00:00\n"
                "- **Agent:** assistant (co-authors: codex)\n"
                "- **Importance:** critical\n"
                "- **Supersedes:** alpha-20260110-0900-old1\n"
                "- **Tags:** #auth #mutex #agent-hub\n"
                "- **Summary:** Replaced naive retry with single-flight mutex compiled via C++ FTLC in getProjectBrief.\n"
                "- **Files Changed:**\n"
                "  - `src/auth/client.ts` — replaced retry with mutex.\n"
                "  - `mcp/memory_mcp.py` — wired MCP bridge.\n"
                "  - `Makefile` — updated C++ build target.\n"
                "\n"
                "## [14:30] (claude) Inline superseded experimental turn\n\n"
                "- **ID:** alpha-20261226-1430-supinline\n"
                "- **Timestamp:** 2026-12-26T14:30:00+00:00\n"
                "- **Agent:** claude\n"
                "- **Status:** superseded\n"
                "- **Tags:** #experiment\n"
                "- **Summary:** Experimental single retry before flight check with mutex fallback.\n"
            )

        # Digest covering alpha-20261226-1400-new2 — primary-first digest deduplication
        with open(os.path.join(base, "projects", "alpha", "2026", "12", "_DIGEST_2026-12.md"), "w", encoding="utf-8") as f:
            f.write(
                "---\ndate: 2026-12-26\nproject: alpha\ntier: digest\n---\n\n"
                "## Monthly Digest 2026-12\n\n"
                "- **ID:** digest-alpha-2026-12\n"
                "- **Timestamp:** 2026-12-26T15:00:00+00:00\n"
                "- **Source IDs:** alpha-20261226-1400-new2\n"
                "- **Tags:** #auth #digest\n"
                "- **Summary:** Monthly rollup: replaced naive retry with single-flight mutex compiled via FTLC.\n"
            )

        # Unicode + fenced ## heading guard (4-backtick fence containing 3-backtick inner block!)
        with open(os.path.join(base, "projects", "beta", "2026", "12", "2026-12-24.md"), "w", encoding="utf-8") as f:
            f.write(
                "---\ndate: 2026-12-24\nproject: beta\n---\n\n"
                "## [18:00] (grok) Shader pipeline 日本語テスト 🚀\n\n"
                "- **ID:** beta-20261224-1800-sh1\n"
                "- **Timestamp:** 2026-12-24T18:00:00+00:00\n"
                "- **Agent:** grok\n"
                "- **Tags:** #webgl #shaders\n"
                "- **Summary:** Fragment shader hot reload with 日本語テスト 🚀.\n"
                "````markdown\n```\n## Not A Real Section\n```\nFenced content stays attached.\n````\n"
            )

        # UTF-8 BOM + CRLF file
        with open(os.path.join(base, "global", "2026", "11", "2026-11-15.md"), "wb") as f:
            f.write(
                b"\xef\xbb\xbf---\r\n"
                b"date: 2026-11-15\r\n"
                b"project: global\r\n"
                b"---\r\n\r\n"
                b"## [08:00] (assistant) Configure FTLC compiler symlink\r\n\r\n"
                b"- **ID:** global-20261115-0800-ftlc\r\n"
                b"- **Timestamp:** 2026-11-15T08:00:00+00:00\r\n"
                b"- **Agent:** assistant\r\n"
                b"- **Tags:** #ftlc #setup\r\n"
                b"- **Summary:** Symlinked ftlc compiler with CRLF test.\r\n"
            )

        # Template ignored by default
        with open(os.path.join(base, "_TEMPLATE.md"), "w", encoding="utf-8") as f:
            f.write("# Template\nTemplate sentinel_template_word should be ignored by default.\n")

        # 1. Cold build + stats (includes projects list & index_persisted)
        rc, out, err = run_ms(base, idx_dir, "--stats", "--format", "json")
        assert_true(rc == 0, f"Stats exit 0 (err={err})")
        st = json.loads(out)
        assert_true(st["index_status"] == "rebuilt" and st["index_persisted"] is True, f"Cold index rebuilt & persisted ({st})")
        assert_true(st["files"] == 6 and st["docs"] == 7, f"Indexed 6 files / 7 docs ({st['files']}/{st['docs']})")
        assert_true(st["briefs"] == 1 and st["digests"] == 1 and st["superseded_docs"] == 2, f"Counts exact: {st}")
        assert_true(sorted(st["projects"]) == ["alpha", "beta", "global"], f"Stats listed projects: {st['projects']}")

        # 2. Stemming + --sync none + primary-first digest dedup
        rc, out, _ = run_ms(base, idx_dir, "compiling", "--mode", "index", "--sync", "none", "--format", "json")
        d = json.loads(out)
        ids_stem = [r["id"] for r in d["results"]]
        assert_true(rc == 0 and d["index_status"] == "cached", "Warm cached query succeeded")
        assert_true(
            d["total_matches"] == 2
            and "alpha-20261226-1400-new2" in ids_stem
            and "global-20261115-0800-ftlc" in ids_stem
            and "digest-alpha-2026-12" not in ids_stem,
            f"Stem 'compiling' matched 'compiled' + 'compiler' and deduped digest: {ids_stem}",
        )

        # 3. Dash/underscore normalization
        rc, out, _ = run_ms(base, idx_dir, "agent-hub", "--mode", "index", "--format", "json")
        assert_true(rc == 0 and json.loads(out)["total_matches"] == 1, "agent-hub matched agent_hub")

        # 4. Edit-distance-1 typo fallback
        rc, out, _ = run_ms(base, idx_dir, "mutx", "--mode", "index", "--format", "json")
        d = json.loads(out)
        assert_true(rc == 0 and d["total_matches"] >= 1 and d["results"][0].get("fuzzy") is True, "Typo 'mutx' fuzzy-matched 'mutex'")

        # 5. Boolean AND / OR / phrase / -exclude
        rc, out, _ = run_ms(base, idx_dir, '"single-flight mutex" OR symlink -symlink', "--mode", "index", "--format", "json")
        d = json.loads(out)
        ids_bool = [r["id"] for r in d["results"]]
        assert_true(
            rc == 0
            and d["total_matches"] == 2
            and "alpha-20261226-1400-new2" in ids_bool
            and "pin-alpha-arch" in ids_bool
            and "global-20261115-0800-ftlc" not in ids_bool,
            f"Phrase + OR + exclude exact: {ids_bool}",
        )

        # 6. OR-branch phrase fallback: failed phrase branch MUST NOT discard a valid OR branch!
        rc, out, _ = run_ms(base, idx_dir, '"single flight" OR mutex', "--project", "alpha", "--mode", "index", "--format", "json")
        d = json.loads(out)
        ids_or = [r["id"] for r in d["results"]]
        assert_true(
            rc == 0 and "alpha-20261226-1430-supinline" in ids_or and "alpha-20261226-1400-new2" in ids_or,
            f"OR branch phrase verification preserved valid OR fallback matches: {ids_or}",
        )

        # 7. Decay + supersession ranking + --active-only
        rc, out, _ = run_ms(base, idx_dir, "auth", "--project", "alpha", "--mode", "index", "--format", "json")
        d = json.loads(out)
        ids = [r["id"] for r in d["results"]]
        assert_true(ids[-1] == "alpha-20260110-0900-old1", f"Old superseded turn ranked last: {ids}")
        assert_true(d["results"][-1]["status"] == "superseded", "Superseded status flagged")
        rc, out, _ = run_ms(base, idx_dir, "auth", "--project", "alpha", "--active-only", "--mode", "index", "--format", "json")
        assert_true("alpha-20260110-0900-old1" not in [r["id"] for r in json.loads(out)["results"]], "--active-only excluded superseded")

        # 8. Path-boundary --file lookup + extensionless Makefile + zero false positives
        rc, out, _ = run_ms(base, idx_dir, "--file", "memory_mcp.py", "--mode", "index", "--format", "json")
        d = json.loads(out)
        assert_true(d["total_matches"] == 1 and d["results"][0]["id"] == "alpha-20261226-1400-new2", "--file memory_mcp.py exact")
        rc, out, _ = run_ms(base, idx_dir, "--file", "auth.py", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 0, "--file auth.py did NOT false-match oauth.py")
        rc, out, _ = run_ms(base, idx_dir, "--file", "ts", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 0, "--file ts did NOT false-match client.ts")
        rc, out, _ = run_ms(base, idx_dir, "--file", "Makefile", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 2, "--file Makefile matched extensionless Makefile mentions")

        # 9. Exact-token --agent filter (no substring false positives)
        rc, out, _ = run_ms(base, idx_dir, "--agent", "al", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 0, "--agent al did NOT false-match claude")
        rc, out, _ = run_ms(base, idx_dir, "--agent", "ex", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 0, "--agent ex did NOT false-match codex")
        rc, out, _ = run_ms(base, idx_dir, "--agent", "codex", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 2, "--agent codex matched primary + co-authored turns")

        # 10. CamelCase + CJK bigrams + C++ tokenization
        rc, out, _ = run_ms(base, idx_dir, "project brief", "--project", "alpha", "--mode", "index", "--format", "json")
        assert_true("alpha-20261226-1400-new2" in [r["id"] for r in json.loads(out)["results"]], "CamelCase getProjectBrief split into project + brief")
        rc, out, _ = run_ms(base, idx_dir, "日本語", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 1 and json.loads(out)["results"][0]["id"] == "beta-20261224-1800-sh1", "Partial CJK bigram '日本語' matched '日本語テスト'")
        rc, out, _ = run_ms(base, idx_dir, "c++", "--mode", "index", "--format", "json")
        assert_true("alpha-20261226-1400-new2" in [r["id"] for r in json.loads(out)["results"]], "Token 'c++' preserved and searchable")

        # 11. Code-fence guard (nested 3-backtick inside 4-backtick) + UTF-8 tight JSON truncation
        rc, out, _ = run_ms(base, idx_dir, "日本語テスト", "--mode", "section", "--format", "json", "--max-chars", "620")
        assert_true(rc == 0 and len(out) <= 620, f"Tight UTF-8 JSON len {len(out)} <= 620")
        d = json.loads(out)
        assert_true(d["truncated"] is True and d["returned"] == 1, "Tight truncation produced valid JSON with 1 trimmed result")

        # 12. UTF-8 BOM + CRLF global lookup & template skip
        rc, out, _ = run_ms(base, idx_dir, "symlink", "--project", "global", "--format", "json")
        assert_true(rc == 0 and json.loads(out)["results"][0]["date"] == "2026-11-15", "BOM + CRLF parsed cleanly")
        rc1, out1, _ = run_ms(base, idx_dir, "sentinel_template_word", "--format", "json")
        rc2, out2, _ = run_ms(base, idx_dir, "sentinel_template_word", "--all", "--format", "json")
        assert_true(json.loads(out1)["total_matches"] == 0 and json.loads(out2)["total_matches"] == 1, "_TEMPLATE.md skipped by default, included with --all")

        # 13. Proper JSON _supersessions.jsonl parsing (reason containing \"old_id\" cannot fool parser)
        with open(os.path.join(base, "_supersessions.jsonl"), "w", encoding="utf-8") as f:
            f.write(
                json.dumps(
                    {
                        "reason": 'fixed "old_id": "fake-id" escaping bug',
                        "old_id": "beta-20261224-1800-sh1",
                        "new_id": "beta-replacement",
                    }
                )
                + "\n"
            )
        rc, out, _ = run_ms(base, idx_dir, "日本語テスト", "--mode", "index", "--format", "json")
        d = json.loads(out)
        assert_true(d["index_status"] == "synced" and d["results"][0]["status"] == "superseded", "String-aware JSON _supersessions.jsonl parser accurate")

        # 14. Inline Status: superseded persists across warm incremental sync!
        rc, out, _ = run_ms(base, idx_dir, "experimental", "--project", "alpha", "--active-only", "--mode", "index", "--format", "json")
        assert_true(json.loads(out)["total_matches"] == 0, "Inline Status: superseded preserved across warm sync")

        # 15. Project aliases + --list-projects + --manifest
        rc, out, _ = run_ms(base, idx_dir, "mutex", "--project", "alpha-repo", "--mode", "index", "--format", "json")
        assert_true(rc == 0 and json.loads(out)["total_matches"] >= 1, "--project resolved alias 'alpha-repo' -> 'alpha'")
        rc, out, _ = run_ms(base, idx_dir, "--list-projects", "--sync", "none", "--format", "json")
        lp = json.loads(out)
        alpha_proj = [p for p in lp["projects"] if p["slug"] == "alpha"][0]
        assert_true("alpha-repo" in alpha_proj["aliases"] and alpha_proj["pin_count"] == 1, f"--list-projects accurate: {alpha_proj}")
        rc, out, _ = run_ms(base, idx_dir, "--manifest", "--project", "alpha-repo", "--sync", "none", "--format", "json")
        mf = json.loads(out)
        assert_true(mf["has_memory"] is True and mf["project"] == "alpha" and "Core Architecture Invariants" in mf["manifest_text"], f"--manifest populated: {mf}")
        rc, out_empty, _ = run_ms(base, idx_dir, "--manifest", "--project", "nonexistent", "--sync", "none", "--format", "text")
        assert_true(rc == 0 and out_empty == "", "--manifest emits 0 bytes in text mode when project has no memories")

        # 16. Binary corruption auto-recovery (FNV-1a64 checksum)
        # Note: test 12 (--all) creates a second .bin cache file; corrupt the exact std index path from --stats!
        idx_file_host = os.path.join(idx_dir, os.path.basename(st["index_path"]))
        assert_true(os.path.exists(idx_file_host), f"Standard binary index file exists: {idx_file_host}")
        with open(idx_file_host, "rb") as f:
            raw = bytearray(f.read())
        raw[-5] ^= 0xFF
        with open(idx_file_host, "wb") as f:
            f.write(raw)
        rc, out, _ = run_ms(base, idx_dir, "mutex", "--mode", "index", "--format", "json")
        d = json.loads(out)
        assert_true(rc == 0 and d["index_status"] == "rebuilt" and d["total_matches"] >= 1, "Corrupt index detected & auto-rebuilt")

        # 17. Targeted --update-file + path traversal rejection + live fingerprint fallback on external edit
        rc_esc, _, _ = run_ms(base, idx_dir, "--update-file", "../../escape.md")
        assert_true(rc_esc != 0, "--update-file rejected path traversal escaping root")

        extra = os.path.join(base, "projects", "beta", "2026", "12", "2026-12-26.md")
        with open(extra, "w", encoding="utf-8") as f:
            f.write(
                "---\ndate: 2026-12-26\nproject: beta\n---\n\n"
                "## [20:30] (assistant) Targeted update test\n\n"
                "- **ID:** beta-20261226-2030-up1\n"
                "- **Summary:** Added unique_token_xyz via --update-file.\n"
            )
        rc, out, _ = run_ms(base, idx_dir, "--update-file", "projects/beta/2026/12/2026-12-26.md")
        upd = json.loads(out)
        assert_true(rc == 0 and upd["index_status"] == "updated" and upd["index_persisted"] is True, "--update-file succeeded & persisted")
        with open(extra, "a", encoding="utf-8") as f:
            f.write("- **Extra:** LIVE_MUTATION_SENTINEL\n")
        rc, out, _ = run_ms(base, idx_dir, "unique_token_xyz", "--sync", "none", "--mode", "section", "--format", "json")
        assert_true("LIVE_MUTATION_SENTINEL" in json.loads(out)["results"][0]["section"], "Live fingerprint mismatch re-parsed fresh content")

        # 18. Calendar date validation rejects impossible dates
        rc_bad_date, _, _ = run_ms(base, idx_dir, "--from", "2026-02-31")
        assert_true(rc_bad_date != 0, "Impossible calendar date 2026-02-31 rejected")

    print("\nALL 18 ENGINE TEST SUITES PASSED!")


if __name__ == "__main__":
    main()
