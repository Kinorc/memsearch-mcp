# Shared Agent Memory (`memsearch-mcp`)

This project shares persistent 3-tier Markdown memory across local coding agents via the `memsearch` MCP server.

## Mandatory Action Gates (Low-Token, Pull-On-Demand)
- **Session start / first change in a project:** Call `get_project_brief(project="<slug>", recent_turns=3)` once (use `list_projects()` if unsure of the slug).
- **Before editing any file you haven't opened this session:** Call `search_memory(file="<filename>", mode="index", active_only=true, limit=5, max_chars=1200)`. Do **not** skip because the code or bug feels familiar.
- **Two-stage recall:** Triage with `mode="index"`, then hydrate `mode="snippet"` or `mode="section"` only for the 1–2 relevant entries.
- **After substantive turns:** Call `log_memory(project, agent="claude", ...)` with exact `files_changed` and `verification`; use `pin_memory` for lasting invariants/gotchas and `supersede_memory` when replacing older decisions.
- Never log secrets, tokens, or raw noisy stdout dumps.
