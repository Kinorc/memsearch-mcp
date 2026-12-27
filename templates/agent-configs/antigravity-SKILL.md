---
name: agent-memory
description: >-
  Use on ANY project coding, file edit, bug fix, refactor, or architecture work
  (including tasks that feel familiar) to check prior invariants and file history
  from persistent Markdown memory before editing, and at the end of substantive
  turns to log, pin, supersede, or compact durable memory via memsearch-mcp.
---

# Shared Agent Memory Workflow (`memsearch-mcp` v3.1)

## Action-Gated Recall Rules (Do NOT Skip on Familiar Tasks)
1. **Once per project session (before first edit):** Call `get_project_brief(project="<slug>", recent_turns=3)` to load Tier 0 `MEMORY.md` + recent active turns. If unsure of the slug (or if it misses), check `did_you_mean` or call `list_projects()`.
2. **Before editing ANY file you haven't opened this session:** Call `search_memory(file="<filename>", mode="index", active_only=true, limit=5, max_chars=1200)`.
3. **Before retrying a failed build/test command or changing infra/config:** Search memory with `mode="index"` for the error keyword or command.
4. **Two-Stage Deep Read:** Only hydrate `mode="snippet"` or `mode="section"` for the 1–2 winning hits from `mode="index"`.

## Persist Durable Knowledge
- **Every substantive turn:** Call `log_memory` (`project`, `agent`, `title`, `summary`, `importance`, `tags`, `decisions`, `files_changed`, `verification`, `open_issues`, `next_steps`).
- **Lasting invariants, commands & gotchas:** Call `pin_memory` with a stable `pin_id` to upsert into `MEMORY.md` (add `aliases` if the repo folder name differs from the project slug).
- **Outdated decisions:** Call `supersede_memory(old_id, new_id, reason)` so raw history stays immutable while old entries down-rank.
- **Monthly rollups:** Call `compact_memory(project, month="YYYY-MM")` to refresh `_DIGEST_YYYY-MM.md` non-destructively.
- **Hygiene:** Never log credentials, API keys, tokens, or raw noisy dumps; skip trivial Q&A turns.
