---
name: agent-memory
description: >-
  Use this skill whenever onboarding onto a project, recalling prior decisions,
  debugging history, file-change history, or tooling setup from persistent Markdown
  memory, and at the end of substantive turns to log, pin, supersede, or compact
  durable memory via memsearch-mcp.
---

# Shared Agent Memory Workflow (`memsearch-mcp`)

## 1. Instant Project Onboarding (Tier 0 Brief)
- At the start of work on any project, call `get_project_brief(project="<slug>", recent_turns=3)` to load the project's living `MEMORY.md` brief plus recent active turns in one low-token call.

## 2. Two-Stage Recall (`search_memory`)
- **Stage 1 (Cheap Triage):** Call `search_memory` with `mode="index"` and narrow filters (`project`, `file`, `tags`, `from_date`, `active_only`). Supports boolean `AND`, `OR` / `|`, `"quoted phrases"`, `-exclude`, stemming, dash/underscore normalization, and typo fallback.
- **Stage 2 (Deep Read):** Call `mode="snippet"` or `mode="section"` only for the 1–2 most relevant turns.

## 3. Persist Durable Knowledge
- **Every substantive turn:** Call `log_memory` (`project`, `agent`, `title`, `summary`, `importance`, `tags`, `decisions`, `files_changed`, `verification`, `open_issues`, `next_steps`).
- **Lasting invariants & gotchas:** Call `pin_memory` with a stable `pin_id` to upsert into `MEMORY.md`.
- **Outdated decisions:** Call `supersede_memory(old_id, new_id, reason)` so raw history stays immutable while old entries down-rank.
- **Monthly rollups:** Call `compact_memory(project, month="YYYY-MM")` to refresh `_DIGEST_YYYY-MM.md` non-destructively.
- **Hygiene:** Never log credentials, API keys, tokens, or raw noisy dumps; skip trivial Q&A turns.
