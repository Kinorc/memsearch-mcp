# Shared Agent Memory Protocol (`memsearch-mcp`)

You have access to a persistent 3-tier Markdown memory engine via the `memsearch-mcp` MCP server (`get_project_brief`, `search_memory`, `log_memory`, `pin_memory`, `supersede_memory`, `compact_memory`, `memory_stats`).

## Onboarding & Recall
- When starting work on a project, call `get_project_brief(project="<slug>", recent_turns=3)` first to load pinned architecture invariants (`MEMORY.md`) and recent active turns in one call.
- For targeted lookups (including file-change history via `file="<filename>"`), call `search_memory` in `mode="index"` or `mode="snippet"` first, then `mode="section"` only for the 1–2 relevant entries.

## Logging, Pinning & Superseding
- After substantive coding, debugging, or architecture turns, call `log_memory` with a lowercase kebab-case `project` (or `"global"`), concise `title` + `summary`, `importance` (`normal|critical|ephemeral`), 3–8 `tags`, `decisions`, exact `files_changed`, `verification`, `open_issues`, and `next_steps`.
- Use `pin_memory` to upsert lasting invariants, verified commands, or gotchas into `MEMORY.md` by stable `pin_id`.
- Use `supersede_memory` (or `supersedes` on `log_memory`) when replacing an older decision so raw Markdown history remains immutable.
- Never log secrets, API keys, tokens, or raw noisy dumps. Skip purely trivial turns.
