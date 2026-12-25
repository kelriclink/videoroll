# B96 durable knowledge vectors (source-only draft)

Explicit dependency: immutable B92 01cd9476659133a564fbf4e8fdebb7e6cbfcd13c
(parent 453ff18d). B92 private commit remains unchanged. No build, test,
real database, external provider, model, credential or file operation.
Both VR_WITH_UNQUALIFIED_KNOWLEDGE_WRITES and
VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS are absent from all normal
targets. Both must be explicitly defined to numeric 1; a defined zero
also holds. New worker entrypoints hold before DB/outbound access.
No route or inventory status changes.

## Source chain

- rust/src/subtitle_embedding_infer_v1.rs: load_db settings and stored key
  or environment fallback -> endpoint -> embed -> retry -> f32 vector ->
  vector literal/model key/hash. Extend B92 remote executor into opaque
  loaded snapshot, same real 3 attempts, 250/500ms retry, pinned HTTPS,
  origin guard, finite f32 and dimension validation. Distinguish FAILED
  ordinary provider outcomes from HELD (security, cancellation, local
  adapter, unqualified response/transport). Held never falls back to a
  successful term write.
- rust/src/subtitle_knowledge_write_v1.rs::Upsert/validate/create/insert:
  existing typed extractor checks original write gate after decode; worker
  rechecks it before any settings/provider access. It prepares trimmed storage row and separate
  original untrimmed field/alias embedding text/hash. Dormant load reads
  original subtitle.translate, bounds/proves entire persisted Value
  then projects only embedding config and secret envelope fields.
  Insitu copy scrubbed; libpq ciphertext buffer lifetime remains to
  qualify. Environment key passed by trusted caller; no implicit live
  secret read. Item worker infers before tx, only openai term ordinary
  failure falls back NULL vector/empty model/hash. Generic nonempty term
  advisory key then SELECT FOR UPDATE; update preserves old vector on
  failure, document always inserts, returned UUID only after commit.
  Existing no-vector term wrapper keeps exact NULL/empty SQL binds.
- rust/src/subtitle_knowledge_import_v1.rs::parse/import: existing parser
  and multipart route not altered. Dormant executor accepts already
  parsed known format, MAX_ROWS 2000, original per-row skip/schema/
  semantic planner, fresh settings load and infer/upsert/commit per row,
  ids in source order, first 50 errors with one-based row string,
  parsed/imported/failed/skipped/ids/errors DTO. Security/size/cancel
  hold aborts; prior committed rows remain, no aggregate fake success.
- rust/src/subtitle_knowledge_rebuild_v1.rs::rebuild: gate, original
  typed filter/limit 1..10000, single embedding snapshot, exact order
  unverified then last_verified_at/created_at/id. Bounded proof/select
  in read-only repeatable read tx, count distinguishes over-budget from
  empty. Separate one main tx before loop, fixed SAVEPOINT/release,
  rollback to savepoint and release after per-row DB failure, count
  disappeared/failed/skipped/updated and first 20 errors. Commit once
  after loop; unknown commit never retried/reported positive. Holds abort
  entire tx; ordinary provider failure retains previous vector. No
  shared DB lane over remote wait; dedicated tx lease/lifetime must be
  actually qualified. Nonstring or trim-empty aliases ignored for
  embedding, raw alias retained.
- rust/src/subtitle_dictionary_v1.rs::promote: share dormant projected
  row execution, existing caller must qualify original entry lookup/
  translation/domain/sources/license/created_by/confidence/status and
  typed authorization. Dictionary dedupe even empty normalized term,
  no added advisory lock, update title/content empty,
  created_by dictionary_import, remote failure retention. Entry fetch/
  original projection and outer DTO held; existing no-key route intact.

## Explicit remaining holds

- Independently qualify exact raw ingress/auth, worker and dedicated DB
  ownership, true provider destination and key binding, request/multipart
  framing and bounded bind/receipt contract. No actual model or provider
  calls allowed. Local OpenVINO trusted root/path invocation still held;
  no synthetic vector success. Public HTTPS subset only.
- serde_json Value unusual numbers/duplicate/depth boundaries, NUL and
  oversized text, f32-max edge, URL/timeout/receipt parity remain
  conservative holds. Raw text planning may hold before settings load
  for oversized input. Error strings sanitize raw DB/provider detail.
- Actual isolated synthetic tests for SQL vector extension/constraints,
  concurrent term dedupe, existing no-vector and dictionary regression,
  successful row/failed row/stale/missing receipt/savepoint rollback,
  import independent commits, rebuild whole tx commit. B92/B85 transport
  regression separately. No status or contract promotion.
- Rebuild has stricter 32MiB all-row budget and 5s SQL statement timeout;
  dedicated lease/cancel/absolute job deadline spanning provider waits
  need qualification. libpq ciphertext projection memory lifetime and
  exact settings precedence/decode must be reviewed before activation.
