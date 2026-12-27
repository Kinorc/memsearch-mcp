# Agent Memory Engine Protocol (`memsearch-mcp`)

Follow this workflow across sessions so all connected AI coding agents share fast, tiered, high-signal long-term memory.

## 1. Project Onboarding (Tier 0 Brief)
- At the start of work on any project, call `get_project_brief(project="<slug>", recent_turns=3)` to pull pinned architecture invariants, verified commands, active gotchas (`MEMORY.md`), and the latest active turns in a single low-token call.

## 2. Token-Efficient Recall (`search_memory`)
- Before guessing or re-exploring past fixes, architectural decisions, or file histories, call `search_memory`:
  - **Stage 1 (Triage):** Use `mode="index"` (cached snapshot) with narrow filters (`project`, `file`, `tags`, `from_date`, `active_only`).
  - **Stage 2 (Deep Read):** Fetch `mode="snippet"` or `mode="section"` only for the 1–2 winning entries.

## 3. Logging, Pinning, Superseding & Compaction
- **After every substantive turn:** Call `log_memory` (`project`, `agent`, `title`, `summary`, `importance`, `tags`, `decisions`, `files_changed`, `verification`, `open_issues`, `next_steps`).
- **Durable invariants / verified commands / gotchas:** Upsert into Tier 0 `MEMORY.md` with `pin_memory` using a stable `pin_id` and `source_turn_id`.
- **Replacing outdated decisions:** Never mutate historical daily logs; call `supersede_memory(old_id, new_id, reason)` (or pass `supersedes=[old_id]` to `log_memory`).
- **Monthly rollups:** Run `compact_memory(project, month="YYYY-MM")` to generate/refresh `_DIGEST_YYYY-MM.md` non-destructively while keeping raw daily logs untouched.
- **Signal hygiene:** Target 10–25 dense lines per turn, include exact file paths and verification results, never log secrets/tokens/raw dumps, and skip purely trivial Q&A turns.
