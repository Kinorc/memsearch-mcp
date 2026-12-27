# `memsearch-mcp`

[![CI](https://github.com/Kinorc/memsearch-mcp/actions/workflows/ci.yml/badge.svg)](https://github.com/Kinorc/memsearch-mcp/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

**A zero-dependency C++23 persistent binary inverted-index memory engine + 7-tool MCP server** that gives AI coding agents (**Antigravity**, **Codex**, **Grok**, **Claude Code**, **Cursor**, or any MCP client) shared, local-first, 3-tier Markdown long-term memory.

Built and iterated in milliseconds with **[Rysana FTLC](https://rysana.com/ftlc)** (and fully compatible with `g++ -std=c++23` and `clang++ -std=c++23` on Linux, macOS, and Windows + WSL2).

![memsearch-mcp 3-Tier Architecture](docs/architecture.jpg)

---

## Why `memsearch-mcp`?

- **Markdown is the Single Source of Truth:** Every memory is plain, human-readable, git-friendly `.md` on your machine—zero vector databases, zero Docker containers, zero API bills, zero lock-in.
- **Sub-Millisecond Persistent Binary Index:** `memsearch` maintains an incremental, **FNV-1a64-checksummed** binary inverted index (`~/.cache/memsearch/idx_<hash>.bin`) with `flock`-serialized atomic `fsync` + `rename` writes. Corrupted or outdated caches auto-rebuild transparently.
- **Built for AI Token Budgets:** Two-stage recall (`index` triage → `snippet` → full `section`), hard `--max-chars` enforcement at UTF-8 codepoint boundaries, guaranteed valid JSON even when truncated, and 1-call Tier 0 onboarding (`get_project_brief`).
- **True Ranking & Non-Destructive Decay:** **BM25 (`k1=1.2, b=0.75`)** with field boosts (heading, tags, file paths), dash/underscore normalization (`agent-hub` ↔ `agent_hub`), stemming (`compiling` ↔ `compiled`), edit-distance-1 typo fallback, `--file` history lookup, and bounded exponential half-life decay—**without ever deleting raw historical logs**.
- **Shared Across All Your Agents:** Mount one lightweight Python 3.10+ stdlib MCP server (`mcp/memory_mcp.py`) in Antigravity, Codex, Grok, Claude Code, and Cursor so every agent reads and writes the same memory store safely with file-locked atomic appends.

---

## 3-Tier Memory Architecture

```text
<MEMSEARCH_MEMORY_ROOT>/
├── _supersessions.jsonl                       # Append-only old_id -> new_id ledger (immutable history)
├── global/
│   ├── MEMORY.md                              # Tier 0: Living global invariants & verified machine paths
│   └── YYYY/MM/
│       ├── YYYY-MM-DD.md                      # Tier 1: Daily cross-project turns
│       └── _DIGEST_YYYY-MM.md                 # Tier 2: Non-destructive monthly rollup
└── projects/
    └── <project-slug>/
        ├── MEMORY.md                          # Tier 0: Living project brief (upserted via pin_memory)
        └── YYYY/MM/
            ├── YYYY-MM-DD.md                  # Tier 1: Daily episodic turns (append-only, never deleted)
            ├── YYYY-MM-DD_<agent>_<slug>.md   # Tier 1: Optional standalone handoff / ADR
            └── _DIGEST_YYYY-MM.md             # Tier 2: Non-destructive monthly digest
```

| Tier | File | Role | Decay Half-Life |
| :--- | :--- | :--- | :--- |
| **Tier 0 (Living Brief)** | `MEMORY.md` | Curated architecture invariants, verified commands, active gotchas | `365d` (`1.20×` boost) |
| **Tier 1 (Episodic Turns)** | `YYYY-MM-DD.md` | Dense per-turn logs with immutable Turn IDs, decisions, files changed, verification | `45d` normal / `365d` critical / `14d` ephemeral |
| **Tier 2 (Monthly Digest)** | `_DIGEST_YYYY-MM.md` | Non-destructive monthly rollup (auto-deduplicated against matching primary turns) | `120d` (`1.05×` boost) |
| **Superseded** | `_supersessions.jsonl` | Cycle-checked append-only supersession edges (preserves raw Markdown) | `7d` (`0.45×` penalty, flagged `superseded`) |

![Non-Destructive Ranking Decay and Token Efficiency](docs/decay-and-tokens.jpg)

---

## Quickstart (30 Seconds)

### 1. Clone & Compile `memsearch`

```bash
git clone https://github.com/Kinorc/memsearch-mcp.git
cd memsearch-mcp
```

**With Rysana FTLC (fastest):**
```bash
ftlc -Wall -Werror -O3 src/memsearch.cpp -o memsearch
```

**Or with `g++` / `clang++` (Linux / macOS / WSL2):**
```bash
make
# Equivalent to: g++ -std=c++23 -Wall -Wextra -Werror -O3 src/memsearch.cpp -o memsearch
```

*(On Windows, compile inside WSL2 Ubuntu using the same command—`mcp/memory_mcp.py` automatically bridges Windows paths to WSL2 and stores the binary index on fast WSL native ext4!)*

### 2. Run the Test Suites

```bash
make test
# Runs tests/test_engine.py (12 engine suites) and tests/test_mcp.py (7-tool MCP JSON-RPC suite)
```

---

## MCP Configuration

`mcp/memory_mcp.py` uses **Python 3.10+ stdlib only** (zero `pip install` needed). Configure via environment variables:

- `MEMSEARCH_MEMORY_ROOT` — directory for your Markdown memory store (default: `~/agent-memory`)
- `MEMSEARCH_BIN` — path to compiled `memsearch` binary (default: `<repo>/memsearch`)
- `MEMSEARCH_WSL_DISTRO` — *(Windows + WSL2 only, optional)* WSL distro name (e.g. `Ubuntu`)
- `MEMSEARCH_INDEX_DIR` — *(optional)* override cache path (default: `~/.cache/memsearch`)

### Antigravity / Claude Code / Cursor (`mcp_config.json` / `.mcp.json`)

```json
{
  "mcpServers": {
    "memsearch": {
      "command": "python3",
      "args": ["-u", "/path/to/memsearch-mcp/mcp/memory_mcp.py"],
      "env": {
        "MEMSEARCH_MEMORY_ROOT": "/path/to/agent-memory",
        "MEMSEARCH_BIN": "/path/to/memsearch-mcp/memsearch",
        "PYTHONUNBUFFERED": "1",
        "PYTHONIOENCODING": "utf-8"
      }
    }
  }
}
```

### Codex CLI & Grok CLI (`~/.codex/config.toml` / `~/.grok/config.toml`)

```toml
[mcp_servers.agent_memory]
command = "python3"
args = ["-u", "/path/to/memsearch-mcp/mcp/memory_mcp.py"]
startup_timeout_sec = 30

[mcp_servers.agent_memory.env]
MEMSEARCH_MEMORY_ROOT = "/path/to/agent-memory"
MEMSEARCH_BIN = "/path/to/memsearch-mcp/memsearch"
```

*(On Windows, point `command` to `python.exe`, use Windows paths like `C:\Users\<YOU>\agent-memory`, and optionally set `MEMSEARCH_WSL_DISTRO = "Ubuntu"`.)*

### Drop-In Agent Rules & Skills
Copy the ready-made templates from [`templates/agent-configs/`](templates/agent-configs/):
- **Antigravity:** `templates/agent-configs/antigravity-SKILL.md` → `~/.gemini/config/Skills/agent-memory/SKILL.md`
- **Codex / Claude Code / Cursor:** `templates/agent-configs/AGENTS.md` → `~/.codex/AGENTS.md` (or project `AGENTS.md`)
- **Grok CLI:** `templates/agent-configs/grok-rule.md` → `~/.grok/rules/agent-memory.md`

---

## The 7 MCP Tools

| Tool | Description |
| :--- | :--- |
| **`get_project_brief`** | 1-call onboarding: loads Tier 0 `MEMORY.md` + latest `N` active turns in bounded valid JSON |
| **`search_memory`** | Full BM25 + decay search (`query`, `project`, `tags`, `agent`, `file`, `tier`, `importance`, `active_only`, `from_date`/`to_date`, `mode`: `index`\|`snippet`\|`section`, `sync`: `auto`\|`none`\|`rebuild`) |
| **`log_memory`** | Lock-safe atomic append with immutable Turn ID (`<project>-YYYYMMDD-HHMMSS-<hex4>`) + instant `--update-file` index sync |
| **`pin_memory`** | Upsert or remove durable invariants, verified commands, or gotchas in `MEMORY.md` by stable `pin_id` + index sync |
| **`supersede_memory`** | Cycle-checked, idempotent append-only supersession in `_supersessions.jsonl` (never mutates historical Markdown) |
| **`compact_memory`** | Non-destructive monthly `_DIGEST_YYYY-MM.md` rollup (atomically regenerated on reruns; raw daily logs untouched) |
| **`memory_stats`** | Inspect binary index health (files, docs, briefs, digests, superseded counts, vocab terms, bytes) or force `--sync rebuild` |

---

## Direct CLI Examples

```bash
# Check persistent binary index stats
./memsearch ~/agent-memory --stats

# Sub-millisecond cached triage (zero Markdown file opens!)
./memsearch ~/agent-memory "auth OR mutex -legacy" --sync none --mode index

# File-history lookup: every past turn that touched a file
./memsearch ~/agent-memory --file src/auth/client.ts --mode index

# Active-only full section lookup with date range & JSON output
./memsearch ~/agent-memory '"single-flight"' --project my-app --from 2026-12-01 --active-only --mode section --format json
```

---

## Design Highlights

- **Crash-Safe Binary Cache:** Writes to `<idx>.tmp.<pid>`, calls `fsync(fd)`, atomically `rename()`s over `<idx>`, and `fsync()`s the parent directory under an exclusive `flock`.
- **Live Snippet Fingerprint Checks:** Before slicing lines from a winning file in `snippet` or `section` mode, `memsearch` checks the file's live `(mtime_ns, size)` against the index—falling back to an on-the-fly re-parse if the file was edited externally.
- **Primary-First Digest Deduplication:** Derived `_DIGEST_YYYY-MM.md` entries never swallow matching primary turns and are automatically suppressed when all of their source turns already matched.
- **Zero-Dependency Portability:** `src/memsearch.cpp` uses pure C++23 + POSIX `stat`/`flock`/`fsync` (Linux, macOS, WSL2); `mcp/memory_mcp.py` uses pure Python 3.10+ stdlib.

---

## License

[MIT](LICENSE)
