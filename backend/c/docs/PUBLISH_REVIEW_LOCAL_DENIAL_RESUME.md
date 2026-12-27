# Local publication review rejection: resumed source-only path

Base 3ed86a8a. Carries forward the narrow local branch from previous
pause commits fb622fc2 and e0652d27 and extends it to additional proven
local provider configuration/size rejections. No external model request,
publisher, browser or gateway transport is allowed by this change.

## Original sources and contract

`rust/src/publish_review.rs::{run_review,review,from_model,
review_model_window,standard_result,ensure_approved,settings,
subtitle_content,fingerprint}`, `publish_meta::{saved,normalized}`,
`bilibili::ArchiveMeta::validate`, `legacy_contracts::read_task`,
`providers::{resolve,selected_model,read_catalog,parse_positive}`,
`settings::effective`, `ai_usage::chat_json`; UI request
`src/web/src/api/publish.ts` POST /tasks/{task_id}/actions/publish_review.

The outer auth, typed task path, saved-meta eager read, metadata schema,
task visibility, source subtitle, normalized rules and fingerprint
generation are unchanged. Disabled and blocked-word branches take
precedence; stale cached config_missing never grants approval. When the
original local selection fails before a model attempt, Rust wraps that
error into standard checked=true, ok=false, mode=config_missing,
risk_tags=[review_unavailable], with original title/summary/subtitle
projection. It then writes fingerprint, approved=false, result and
checked_at to rust-owned task. A successful forced check is not equivalent
to approved content. No usage entry exists without an actual model
attempt. The C source follows that actual local branch.

## Exact local proof

- Preserve the two original effective global profile reads (explicit
  selection then inherited selection) in order under read-committed.
  Missing/legacy selection and Index-Translate selection fail locally.
- Bounded read-only profile projection and selected provider/model
  first-match identity. Missing or non-array catalog/models, missing
  provider/model, >200 providers (Rust read_catalog cap) produce known
  local rejection; >10,000 selected models or unsafe deep/large/RawValue
  JSON settings remain held instead of guessing. Only a scalar boolean
  catalog verdict crosses the DB boundary. No selected API key, base URL
  value, or model credential is returned or decoded.
- Additional exact local reasons: first selected provider base missing
  or nonstring; unsupported string API type (missing/nonstring falls back
  to openai); canonical representable positive integer/string context/
  output <=2^53-1 with output>=context. Proven context <6144 also cannot
  satisfy the Rust review's minimum 4096 metadata overhead + 1024
  reserve + 1024 available context, irrespective of actual text.
  Canonical numeric subset only, no reinterpretation of noncanonical
  lexical/provider settings. Earlier credential error, if any, also
  yields the same original negative review; no actual credential reads.
- Valid or unqualified selection remains 501 on the normal no-transport
  path, no fingerprint/result mutation. No synthetic successful model
  review or usage row. Existing separate fixture and trusted transport
  authority requirements remain unchanged.

Actual local durable denial writes use the already existing bounded
worker transaction, original settings advisory lock and task ownership
update, cancellation before commit, actual commit confirmation. No
additional database schema or API route, no production deployment. The
normal physical subtitle reader, exact numeric fingerprint and bounded
JSON subset limitations remain as previously documented. The old
read-committed locking is conservative; actual network reviews retain
their separate unlocked provider and owner qualification.

## Future tests

Extended existing private-PG Rust/C source fixture
`tests/publish_review_run_differential.py --fixture-netns`:
missing/legacy/Index-Translate selection, missing provider/model,
first duplicate provider/model semantics, provider cap, bad base/API
type, exact context/output invalid and provably insufficient context,
valid/unsupported numeric hold C-only. Compare original typed
review response, fingerprint, persisted negative task receipt, and
unchanged usage/publish/job state; existing lock/rollback/metadata and
disabled/rule precedence coverage retained. No invocation of Rust model
on present or unqualified candidate; synthetic invalid host only in
C-held case. Static diff and fixture Python syntax checked; neither
build nor actual test/DB/network/provider action performed. API inventory
continues partial, not complete contract-verified.

**Fixture execution hold:** independent source review found the existing test
wrapper still uses weak name-only PostgreSQL startup/removal, untraced C API
startup and an interactive lock holder without exact PID/group ownership.
Before actually invoking the extended fixture, port it to the B83/B88
owned-container/connection/role trace, binary SHA, bounded HTTP response and
ordered positive-absence cleanup patterns. These are test-execution holds;
the active reviewed source does not depend on the fixture or mint a model
receipt.
