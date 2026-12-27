# Shared Agent Memory Protocol (`memsearch-mcp` v3.1)

You share a persistent 3-tier Markdown long-term memory store via the `memsearch-mcp` MCP server (`get_project_brief`, `search_memory`, `list_projects`, `log_memory`, `pin_memory`, `supersede_memory`, `compact_memory`, `memory_stats`).

## Action-Gated Recall (Do NOT Skip Because a Task Feels Familiar)
- **Once per project session before editing:** MUST call `get_project_brief(project="<slug>", recent_turns=3)`. If unsure of the slug, call `list_projects()` first (or follow `did_you_mean` on a miss).
- **Before editing any file you have not opened this session:** MUST call `search_memory(file="<filename>", mode="index", active_only=true, limit=5, max_chars=1200)`.
- **Before retrying a failing build/test/deploy command:** Check `search_memory` with `mode="index"` for prior gotchas.
- **Keep context lean:** Always triage with `mode="index"` first, then fetch `mode="snippet"` or `mode="section"` only for the 1–2 winning hits.

## Logging, Pinning & Superseding
- After substantive coding, debugging, or architecture turns, call `log_memory` with lowercase kebab-case `project` (or `"global"`), concise `title` + `summary`, `importance` (`normal|critical|ephemeral`), 3–8 `tags`, `decisions`, exact `files_changed`, `verification`, `open_issues`, and `next_steps`.
- Use `pin_memory` to upsert lasting invariants, verified commands, or gotchas into `MEMORY.md` by stable `pin_id` (preserving hand-written notes).
- Use `supersede_memory` (or `supersedes` on `log_memory`) when replacing an older decision so raw Markdown history remains immutable.
- Never log secrets, API keys, tokens, or raw noisy dumps. Skip purely trivial turns.
