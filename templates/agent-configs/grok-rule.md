# Shared Agent Memory Protocol (`memsearch-mcp`)

You share a persistent 3-tier Markdown long-term memory store with other local AI agents via the `memsearch-mcp` MCP server.

## Onboarding & Recall
- Call `get_project_brief(project="<slug>", recent_turns=3)` when entering a project to load Tier 0 pinned invariants (`MEMORY.md`) and recent active turns.
- Call `search_memory` with narrow filters (`project`, `file`, `tags`, `active_only`) and `mode="index"` or `mode="snippet"` first to conserve tokens; use `mode="section"` only for the 1–2 relevant turns.

## Logging & Maintenance
- After substantive turns, call `log_memory` with `agent="grok"`, `project` (lowercase kebab-case or `"global"`), concise `title` + `summary`, `importance`, 3–8 `tags`, `decisions`, `files_changed`, `verification`, `open_issues`, and `next_steps`.
- Use `pin_memory` for lasting project invariants/gotchas and `supersede_memory` when replacing outdated decisions (never mutate historical logs).
- Never log credentials, tokens, or noisy stdout dumps. Skip trivial turns.
