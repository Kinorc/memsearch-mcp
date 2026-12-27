# Agent Memory Engine Protocol (`memsearch-mcp` v3.1)

Follow this workflow across sessions so all connected AI coding agents share fast, tiered, high-signal long-term memory without per-turn context bloat.

## 1. Action-Gated Recall (Do NOT Skip on Familiar Tasks)
- **Once per project session before editing:** Call `get_project_brief(project="<slug>", recent_turns=3)` to pull Tier 0 `MEMORY.md` invariants, verified commands, active gotchas, and the latest active turns. If unsure of the project slug, call `list_projects()` first (or follow `did_you_mean` on a miss).
- **Before editing any file you haven't opened this session:** Call `search_memory(file="<filename>", mode="index", active_only=true, limit=5, max_chars=1200)` to check file history and prior gotchas.
- **Before retrying a failed build/test command or changing infra/config:** Search memory with `mode="index"` for the error keyword or command.
- **Two-stage deep read:** Fetch `mode="snippet"` or `mode="section"` only for the 1–2 winning entries from `mode="index"`.

## 2. Per-Turn Logging, Pinning, Superseding & Compaction
- **After every substantive turn:** Call `log_memory` (`project`, `agent`, `title`, `summary`, `importance`, `tags`, `decisions`, `files_changed`, `verification`, `open_issues`, `next_steps`).
- **Durable invariants / verified commands / gotchas:** Upsert into Tier 0 `MEMORY.md` with `pin_memory` using a stable `pin_id` and `source_turn_id` (optionally add `aliases` if the repo folder name differs from the slug).
- **Replacing outdated decisions:** Never mutate historical daily logs; call `supersede_memory(old_id, new_id, reason)` (or pass `supersedes=[old_id]` to `log_memory`).
- **Monthly rollups:** Run `compact_memory(project, month="YYYY-MM")` to generate/refresh `_DIGEST_YYYY-MM.md` non-destructively while keeping raw daily logs intact.
- **Signal hygiene:** Target 10–25 dense lines per turn, include exact file paths and verification results, never log secrets/tokens/raw dumps, and skip purely trivial Q&A turns.
