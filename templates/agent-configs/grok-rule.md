# Shared Agent Memory Protocol (`memsearch-mcp` v3.1)

You share a persistent 3-tier Markdown long-term memory store with other local AI agents via the `memsearch-mcp` MCP server.

## Action-Gated Recall (Do NOT Skip on Familiar Tasks)
- **Once per project session before editing:** MUST call `get_project_brief(project="<slug>", recent_turns=3)` (call `list_projects()` if unsure of the slug).
- **Before editing any file you haven't opened this session:** MUST call `search_memory(file="<filename>", mode="index", active_only=true, limit=5, max_chars=1200)`.
- **Two-stage recall:** Always triage with `mode="index"` first; hydrate `mode="snippet"` or `mode="section"` only for the 1–2 winning turns.

## Logging & Maintenance
- After substantive turns, call `log_memory` with `agent="grok"`, `project` (lowercase kebab-case or `"global"`), concise `title` + `summary`, `importance`, 3–8 `tags`, `decisions`, exact `files_changed`, `verification`, `open_issues`, and `next_steps`.
- Use `pin_memory` for lasting project invariants/gotchas (preserving hand-written notes) and `supersede_memory` when replacing outdated decisions (never mutate historical logs).
- Never log credentials, tokens, or noisy stdout dumps. Skip trivial turns.
