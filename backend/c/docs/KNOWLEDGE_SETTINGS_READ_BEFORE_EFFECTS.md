# Knowledge and dictionary promotion settings-before-effects qualification

Dependency: the checked PostgreSQL rollback/quarantine API from `d6f4e906`.

Original `subtitle_embedding_infer_v1.rs::load_db` reads the entire stored
`serde_json::Value` before loading settings. A SQLx JSON decode failure is
`AppError::Database` (generic HTTP 500), even for an unrelated over-deep or
out-of-range JSON field. Original knowledge upsert, import, rebuild and
`subtitle_dictionary_v1.rs::promote` call this loader before provider/persistence
operations. The previous active C loader projected selected fields without
proving the whole stored Value, so it could issue a provider request or commit an
OpenAI no-key term fallback after Rust would have rejected that settings row.

The active C snapshot SELECT now uses the original 127-container decoding
boundary, rejects definitely out-of-range numeric JSON, holds conservative
near-max numeric/raw-value-marker/size cases, and projects only selected
settings plus the three used OpenAI nested fields. Unknown unrelated nested
credential values do not cross the DB projection. Read-only transaction,
3-second statement timeout, checked ROLLBACK acknowledgement and a fresh
cancel/deadline check precede credential decode or provider invocation. Failed
release quarantines the connection and interrupts the operation; no durable
write is inferred from read-only cleanup. Active dictionary promotion likewise
requires its entry/source SHARE-lock read transaction to acknowledge rollback
before the separate embedding/persistence path. An earlier committed knowledge
import row is never retried as part of an unconfirmed release. Known full Value
decode failure maps to ordinary internal server error; bounded local holds are
still explicit and do not falsely report full contract parity.

The positive fallback still uses Rust's original `embed` error/no-key policy
and the same `COALESCE`/model/hash update semantics. Nested timeout fallback is
unchanged after comparison: the Rust view's `present` and `n` helpers select the
view default for a present, nonnumeric nonempty nested value. No new provider,
config or credential authority was added.

`tests/knowledge_snapshot_read_http.py` provides a deferred actual Rust/C dual
entrypoint fixture: successful no-key term update preserving stale vector/model/
hash; failed rebuild preserving rows; deep/out-of-range unknown stored JSON
rejected before effects; C-only bounded case; private uniquely observed C
settings-read connection termination, failed rollback acknowledgement, no DB
mutation and remaining pool slot recovery. All data is synthetic disposable PG;
no provider key. This migration only checks source syntax and whitespace. Actual
fixture execution, exact transport/SQL cancellation deadline bounds and complete
contract parity remain to be qualified.
