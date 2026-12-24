# Dormant synthetic knowledge-create vector bind tuple

Original `rust/src/subtitle_knowledge_write_v1.rs::{create,validate,insert}`,
`subtitle_embedding_infer_v1.rs::{load_db,embed_text,embed,hash_text,
model_key,vector_component,vector_literal}`; frontend
`src/web/src/pages/KnowledgeBasePage.tsx::saveItem`; schema
`rust/tests/bootstrap_legacy_for_integration.sql:495`. Original validated
Upsert loads settings before embedding. Stored aliases are trimmed/filtered
but **embedding text uses the original body.aliases**, dropping only
exact empty aliases before joining. Full labeled text then trimmed per
line and skips suffix-colon lines. Valid kind's type line is nonempty,
but the original empty-text shortcut is retained. Embedding success
returns vector; original local checks dimensions and nonzero, original
OpenAI checks dimensions and may return zero. OpenAI term catches any
embedding error and falls back to no vector; document/local propagates
error. `literal`, SHA256 hash, `provider:model` only when vector Some,
otherwise null literal and empty model/hash. In original SQL dedupe update
COALESCE preserves existing embedding on no vector, CASE preserves
metadata when empty strings, inserts bind null/empty when no vector.
No SQL performed here and no row/id/HTTP success fabricated.

Current C `subtitle_knowledge_term.c` provides separate pure row
preparation plus dormant no-vector transaction prototype; existing
`subtitle_embedding_text.c` and `subtitle_embedding_literal.c` were
independently qualified. New `vr_knowledge_vector_bind` only composes
those actual C components into internal tuple from already-validated
fictional typed term/document fields, raw aliases and already-loaded
fictional local/openai provider/model. Validated premise covers other
Upsert fields, additionally require valid kind and nonblank term and
translation or document title/content; no actual config/credentials.
Already accepted synthetic vector is exact binary32 bits (finite,
expected dimensions 1..4096, nonzero local), no raw response, transport,
model or runtime. Only injected `Unavailable` result supported, i.e. a
subset of original all embedding failures; term OpenAI fallback only
and document/local sanitized 502 for that outcome. Never interpret
unimplemented provider as real failed embedding. Failed outcome ignores
fictional vector, and empty text (unreachable for qualified valid kind)
would skip outcome as original. No vector success yields no hash/model.
Model UTF8 <=4096 bytes and no embedded NUL (conservative bind guard);
text cap/alias cap inherited from existing text implementation.
Pure test-only EXCLUDE_FROM_ALL target; existing code only linked for
pure text, SHA256 and literal. No real host/config/model/files, actual
provider, data/credentials, DB/SQL/read/write, network, route/registry
or production changes.

Source oracle extracts exact Rust create text/vector/fallback/literal/
hash/model branch and shared pure helpers, substitutes only injected
fictional already returned binary32 vector or unavailable outcome for
actual embed (no runtime call). Test covers raw alias vs storage trim,
Unicode, embedded NUL in hashed text, suffix-colon, SHA256, model key,
finite f32 including extreme/subnormal, local nonzero, OpenAI zero,
term fallback vs doc/local error, dimensions/invalid specimen holds and
ignored non-returned vector. Ready status0 denotes internal bind tuple
only. Run with compatible `VIDEOROLL_SERDE_JSON_RLIB`,
`VIDEOROLL_SHA2_RLIB`, `VIDEOROLL_HEX_RLIB` and
`python3 -B backend/c/tests/knowledge_vector_bind_differential.py <binary>`.
