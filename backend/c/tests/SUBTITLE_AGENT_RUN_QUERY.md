# Agent history: list and detail GET parity

Scope: [HTTP audit](../docs/RUST_C_API_AUDIT_20261228.tsv) rows 202–203 and
234–235. The browser and standalone roles use different guards. The Rust
oracle is `subtitle_remaining_v1::{agent_runs,agent_run,hydrate_empty_steps}`,
with `browser_gateway_v1` and `legacy_service_v1` ahead of the handler.

Before this fix, Rust returned 200 for a seeded run identified by a simple,
braced or URN UUID. C returned browser 404 or standalone 400. A malformed
`task_id` produced only a generic C query error, and the standalone detail
returned JSON instead of the Rust plain-text extractor error. The earlier
test skipped body comparisons for these errors.

The C HTTP handler now uses the existing UUID extractor for both inputs,
binding a canonical UUID to the unchanged history SQL. Invalid detail IDs
still yield a browser JSON 404 but a standalone plain-text 400 after HMAC.
Typed extraction, including UUID errors, precedes business validation. A
duplicate known key is rejected before parsing its second value. No change
to authorization, the route inventory, event hydration or writes.

Run from the project root with two local builds, permission to create mount
and network namespaces, `strace`, `ip`, Docker and cached `pgvector/pgvector:pg18`:

```sh
python3 -B backend/c/tests/subtitle_agent_runs_differential.py --rust "$RUST_BIN" --c "$C_BIN"
```

2026-12-30: 101 matching GET pairs per role. Compare status, Content-Type,
typed JSON or exact plain bytes for list/summary, descendants and orphan
handling, event ordering, five UUID spellings, missing records, malformed
inputs, seven duplicate keys and authentication precedence. The four HTTP
processes use a private read-only login and traced Unix-socket PG connections.
Seven table snapshots including events, operation receipts and outbox remained
unchanged. This synthetic fixture does not qualify concurrent history changes,
raw request-target handling, all URL encodings, or large response limits.
