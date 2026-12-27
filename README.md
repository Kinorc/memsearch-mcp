# `memsearch-mcp`

[![CI](https://github.com/Kinorc/memsearch-mcp/actions/workflows/ci.yml/badge.svg)](https://github.com/Kinorc/memsearch-mcp/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

**A zero-dependency C++23 persistent binary inverted-index memory engine + 8-tool MCP server + opt-in deterministic lifecycle hooks** that gives AI coding agents (**Antigravity**, **Claude Code**, **Cursor**, **Codex**, **Grok**, or any MCP client) shared, local-first, 3-tier Markdown long-term memory—with **zero per-turn context bloat**.

Built and iterated in milliseconds with **[Rysana FTLC](https://rysana.com/ftlc)** (and fully compatible with `g++ -std=c++23` and `clang++ -std=c++23` on Linux, macOS, and Windows + WSL2).

![memsearch-mcp 3-Tier Architecture](docs/architecture.jpg)

---

## Why `memsearch-mcp`?

- **Markdown is the Single Source of Truth:** Every memory is plain, human-readable, git-friendly `.md` on your machine—zero vector databases, zero Docker containers, zero API bills, zero lock-in.
- **Crash-Safe, Lock-Serialized Binary Index:** `memsearch` maintains an incremental, **FNV-1a64-checksummed** binary inverted index (`~/.cache/memsearch/idx_<hash>.bin`) with shared/exclusive POSIX `flock` (`LOCK_SH` concurrent reads, `LOCK_EX` writes), `fsync` + atomic `rename` swaps, and automatic rebuild on corruption. Markdown mutations use OS kernel advisory locks (`fcntl.flock` / `msvcrt.locking`) + atomic temp-file replacement so concurrent agents never lose updates or read torn writes.
- **Zero Per-Turn Bloat — Without Letting Models Skip Lookups:**
  - **100% pull-on-demand MCP tools** with two-stage recall (`index` triage → `snippet` → full `section`), strict `max_chars` enforcement at UTF-8 codepoint boundaries, guaranteed valid JSON even when truncated, and 1-call Tier 0 onboarding (`get_project_brief`).
  - **Session-level protocol push** via MCP `InitializeResult.instructions` + tool `annotations` + `list_projects` + automatic `did_you_mean` & `aliases:` resolution (so a slightly wrong slug never looks like empty memory).
  - **Opt-in deterministic lifecycle hooks (`hooks/memsearch_hook.py`):** `SessionStart` injects a tiny ~80–150 token table-of-contents manifest once per session (**0 tokens** when empty), and `PreToolUse` checks `memsearch --file <name> --sync none --mode index` (~1ms) once per file per session—staying **100% silent (0 tokens)** when no history exists and surfacing only the 1–3 matching index hits right before an edit touches a file with recorded gotchas.
- **True Ranking & Non-Destructive Decay:** **BM25 (`k1=1.2, b=0.75`)** with field boosts (heading, tags, file paths), camelCase splitting (`getProjectBrief`), CJK/Unicode bigrams, dash/underscore normalization (`agent-hub` ↔ `agent_hub`), `c++`/`c#` preservation, conservative stemming, deterministic scope-aware typo fallback, path-boundary `--file` history lookup (including `Makefile`/`Dockerfile`), and bounded exponential half-life decay—**without ever deleting raw historical logs**.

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
        ├── MEMORY.md                          # Tier 0: Living project brief (lossless pin_memory + aliases)
        └── YYYY/MM/
            ├── YYYY-MM-DD.md                  # Tier 1: Daily episodic turns (append-only, never deleted)
            ├── YYYY-MM-DD_<agent>_<slug>.md   # Tier 1: Optional standalone handoff / ADR
            └── _DIGEST_YYYY-MM.md             # Tier 2: Non-destructive monthly digest
```

| Tier | File | Role | Decay Half-Life |
| :--- | :--- | :--- | :--- |
| **Tier 0 (Living Brief)** | `MEMORY.md` | Curated architecture invariants, verified commands, active gotchas, optional `aliases:` | `365d` (`1.20×` boost) |
| **Tier 1 (Episodic Turns)** | `YYYY-MM-DD.md` | Dense per-turn logs with immutable Turn IDs, decisions, files changed, verification | `45d` normal / `365d` critical / `14d` ephemeral |
| **Tier 2 (Monthly Digest)** | `_DIGEST_YYYY-MM.md` | Non-destructive monthly rollup (auto-deduplicated against matching primary turns) | `120d` (`0.95×` mixed queries) |
| **Superseded** | `_supersessions.jsonl` | Cycle-checked supersession edges across ledger + inline tags (preserves raw Markdown) | `7d` (`0.45×` penalty, flagged `superseded`) |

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

*(On Windows, compile inside WSL2 Ubuntu using the same command—`mcp/memory_mcp.py` and `hooks/memsearch_hook.py` automatically bridge Windows paths to WSL2 and store the binary index on fast WSL native ext4!)*

### 2. Run All 4 Test Suites

```bash
make test
# Runs:
#   tests/test_engine.py      (18 C++23 engine suites)
#   tests/test_mcp.py         (8-tool MCP JSON-RPC + lossless pin + strict budget suite)
#   tests/test_concurrency.py (8-process parallel write/read/checksum stress test)
#   tests/test_hooks.py       (Antigravity + Claude Code lifecycle hook tests)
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

---

## Preventing Skipped Lookups (Without Per-Turn Bloat)

Pure pull-only memory keeps context clean, but models tend to skip lookups when a task *feels familiar*. `memsearch-mcp` v3.1 solves this in three lightweight, opt-in layers:

1. **Built-in MCP Session Protocol & Project Discovery:** `initialize` sends a concise ~140-token protocol once per session, `list_projects` exposes all indexed slugs/aliases, and `get_project_brief` returns `did_you_mean` + `available_projects` on a miss instead of a silent empty response.
2. **Action-Gated Drop-In Rules ([`templates/agent-configs/`](templates/agent-configs/)):**
   - **Antigravity:** `antigravity-SKILL.md` → `~/.gemini/config/Skills/agent-memory/SKILL.md`
   - **Claude Code:** `CLAUDE.md` → project or `~/.claude/CLAUDE.md`
   - **Cursor:** `cursor-agent-memory.mdc` → `.cursor/rules/agent-memory.mdc` (`alwaysApply: true`)
   - **Codex:** `AGENTS.md` → `~/.codex/AGENTS.md` (or project `AGENTS.md`)
   - **Grok CLI:** `grok-rule.md` → `~/.grok/rules/agent-memory.md`
3. **Opt-In Deterministic Lifecycle Hooks ([`hooks/memsearch_hook.py`](hooks/memsearch_hook.py) & [`templates/hooks/`](templates/hooks/)):**
   - **`SessionStart` (once per session):** Runs `memsearch --manifest --project <slug> --sync none` (~1ms). Emits **0 tokens (`{}`)** if the workspace has no memories, or a ~80–150 token TOC of pinned titles + tracked filenames if it does.
   - **`PreToolUse` (on file edit, at most once per file per session):** Runs `memsearch --file <basename> --sync none --mode index --active-only --limit 3`. Emits **0 tokens (`{}`)** when there are no hits; surfaces only the 1–3 matching index hits when recorded history exists for that exact file (non-blocking `additionalContext` in Claude Code; optional one-shot `--mode nudge` in Antigravity).
   - Map any repo folder to a project slug via `aliases: [my-repo]` in `MEMORY.md` frontmatter or a one-line `.memsearch-project` file in the workspace root.

---

## The 8 MCP Tools

| Tool | Description |
| :--- | :--- |
| **`get_project_brief`** | 1-call onboarding: loads Tier 0 `MEMORY.md` + latest `N` active turns under a strict `max_chars` cap; resolves aliases and returns `did_you_mean` on miss |
| **`list_projects`** | Returns a compact catalog of all indexed projects, aliases, pin counts, active turn counts, pinned titles, and tracked files from the binary cache |
| **`search_memory`** | Full BM25 + decay search (`query`, `project`, `tags`, `agent`, `file`, `tier`, `importance`, `active_only`, `from_date`/`to_date`, `mode`: `index`\|`snippet`\|`section`, `sync`: `auto`\|`none`\|`rebuild`) |
| **`log_memory`** | OS-locked atomic turn append with immutable Turn ID (`<project>-YYYYMMDD-HHMMSS-<hex8>`) + verified `--update-file` index sync |
| **`pin_memory`** | Losslessly upsert or remove durable invariants, verified commands, or gotchas in `MEMORY.md` by stable `pin_id` (preserves custom frontmatter & hand-written sections) |
| **`supersede_memory`** | Cycle-checked (across both ledger & inline edges), idempotent atomic supersession in `_supersessions.jsonl` |
| **`compact_memory`** | Lock-serialized, non-destructive monthly `_DIGEST_YYYY-MM.md` rollup (raw daily logs untouched) |
| **`memory_stats`** | Inspect binary index health (files, docs, briefs, digests, superseded counts, vocab terms, bytes, projects) or force `--sync rebuild` |

---

## Direct CLI Examples

```bash
# Check persistent binary index stats & indexed projects
./memsearch ~/agent-memory --stats --format json

# List all indexed projects, aliases, and tracked files (~1ms cached)
./memsearch ~/agent-memory --list-projects --sync none --format json

# Emit compact SessionStart TOC manifest (0 bytes in text mode when empty!)
./memsearch ~/agent-memory --manifest --project my-app --sync none

# Sub-millisecond cached triage (zero Markdown file opens!)
./memsearch ~/agent-memory "auth OR mutex -legacy" --sync none --mode index

# Path-boundary file-history lookup (auth.py never false-matches oauth.py; Makefile supported)
./memsearch ~/agent-memory --file src/auth/client.ts --mode index

# Active-only full section lookup with date range & JSON output
./memsearch ~/agent-memory '"single-flight"' --project my-app --from 2026-12-01 --active-only --mode section --format json
```

---

## Design Highlights

- **Two-Layer Concurrency & Crash Safety:** Markdown writes use OS kernel advisory locks (`fcntl.flock` / `msvcrt.locking`) + atomic temp-file `fsync` + `os.replace()`. Binary index reads use shared `flock(LOCK_SH)` (concurrent readers scale in parallel), while writes use exclusive `flock(LOCK_EX)` + `O_EXCL` temp file + `fsync(fd)` + atomic `rename()` + `fsync(dir_fd)`. Tested in CI with an 8-process parallel stress test.
- **TOCTOU-Free Live Snippet Checks:** Before slicing lines in `snippet` or `section` mode, `memsearch` opens the file once and validates `fstat(fd)` + content hash against the index—falling back to an exact-ID re-parse if the file changed externally.
- **Lossless Tier 0 Briefs:** `pin_memory` preserves custom YAML frontmatter, intro notes, fenced code blocks (including nested backtick fences), and unmanaged hand-written `##` sections verbatim.
- **Zero-Dependency Portability:** `src/memsearch.cpp` uses pure C++23 + POSIX `stat`/`flock`/`fsync` (Linux, macOS, WSL2); `mcp/memory_mcp.py` and `hooks/memsearch_hook.py` use pure Python 3.10+ stdlib.

---

## License

[MIT](LICENSE)
