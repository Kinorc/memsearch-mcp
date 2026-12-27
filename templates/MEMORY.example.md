---
schema: 1
project: my-app
tier: brief
date: 2026-12-26
updated: 2026-12-26T12:00:00+00:00
---

# my-app — Living Project Brief

## [PINNED] Single-Flight Auth Token Refresh

- **ID:** `pin-my-app-auth-refresh`
- **Category:** Architecture & Invariants
- **Importance:** critical
- **Tags:** #auth #jwt #concurrency
- **Updated:** 2026-12-26T12:00:00+00:00
- **Summary:** All concurrent 401 responses serialize behind a single-flight refresh promise in `src/auth/client.ts` with a hard retry limit of 1.

## [PINNED] Local Integration Test Command

- **ID:** `pin-my-app-test-cmd`
- **Category:** Verified Paths & Commands
- **Importance:** critical
- **Tags:** #testing #ci
- **Updated:** 2026-12-26T12:00:00+00:00
- **Summary:** Run `npm run test:integration` with `TEST_DB_URL` pointed at the local Docker Postgres container on port 5433.
