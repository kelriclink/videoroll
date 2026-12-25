# B103 publish review model runtime source draft

Independent base 453ff18d. No compile/test/PG, account, model/service, media,
Worker or production execution. The existing HTTP route still calls
`vr_publish_review_run` with NULL transport and retains the former 501
AI-path hold. Both adapter-aware C entry points hard-reject before any new
effects unless an independently reviewed build sets numeric
`VR_ENABLE_QUALIFIED_PUBLISH_REVIEW_TRANSPORT=1`; no repository target sets it.
NULL HTTP deterministic disabled/blocked behavior is unchanged. No route
inventory/alias/activation changes.

## Rust and C mapping

`rust/src/publish_review.rs::run_review` reads visible task, eagerly loads
saved metadata even with explicit meta, normalizes through
`publish_meta::normalized` and validates typed ArchiveMeta. Existing C
`publish_review.c::vr_publish_review_run` already implements that request,
settings/metadata/subtitle read, fingerprint revision=3, disabled
non-persistence, full Unicode blocked-word scan and durable negative report.
The same path now has an internal adapter-aware entry (not a request DTO).
It preserves exact body/path/visibility order and deterministic behavior;
no blocked word proceeds only if an actual qualified adapter was supplied.
Input missing projects its own negative result (ordinary validated metadata
normally has a title). Original GET readback remains fingerprint-bound.

`from_model` obtains effective profile, resolves provider/model with
`providers::resolve` (which rereads the effective profile), then clips
timeout 10–120 s. C uses existing real model_provider resolver and source
settings keys. Bounded SQL qualifies original whole catalog, selects the
first matching row in ordinal order, rejects >200, and returns only that
provider entry rather than unrelated credentials. Explicit selected IDs
do not fall back to a different account/model. No secret is logged; resolver
cleanses decoded key. Full malformed/oversized settings and unqualified
local failures are held; ordinary missing/invalid selected configuration
returns the original conservative unavailable mode.

`review_model_window`: exact fixed system instruction, developer rules
trim/cap4000, user JSON nested string in Rust map order including title120,
summary3000, complete scalar window, index/total, temperature=0,
json_object, existing provider OpenAI options (no manual max_tokens or
stream setting and no application retries). Original window context
overhead byte budget and scalar width/overlap preserved through existing
model core. Refactor that core to streaming accumulator shared by the old
offline fixture, retaining at most 20 normalized unique risks and current
reason; one actual bounded envelope per reached batch, early rejection,
strict boolean approved, same reason and counts. No entire response corpus
retained. No incomplete or invalid report can yield approval.

The transport contract requires a real terminal attempt from an independently
qualified B92 HTTPS POST adapter (or its future reviewed successor), with
original bounded byte/timeout/cancellation, verified egress identity,
decoded JSON/SSE semantics, no redirects/retries or unverified address
fallback, transferred envelope ownership. No adapter implementation or
HTTP caller is supplied here: do not supply request booleans or fabricated
responses. Existing model_usage service records exactly one observed terminal
attempt before parsing structured inner report, best-effort as Rust; no
prompt/body/credential/raw response logging. Actual usage projection still
needs independent parity (C generic error messages and canceled/local
classification are holds). Terminal local/unknown/unsafe outcomes do not
manufacture a provider result or approval.

`review`: capture metadata/settings/subtitle fingerprint under existing
read lock, release all transaction/advisory+task locks before provider IO
or usage persistence. Actual model result gets full standard report with
batch fields, current RFC3339 check timestamp and bool approval; ordinary
provider/config/structured response unavailable returns original
config_missing reason/risk, never approval. Cancel/local holds do not write
a review. One original standalone UPDATE by task id AND runtime_owner='rust',
fingerprint/result/approval/time atomically, after actual review. Existing
blocked-word transaction remains unchanged in side effects, disabled never
writes. Rust intentionally does not re-lock metadata across network; any
concurrent change invalidates recorded snapshot by fingerprint comparison;
no broad rollback of actual already-recorded usage on final update failure.

## Follow-up acceptance

Run original core regressions after refactor; private synthetic immutable
transport receipts only until B92 adapter acceptance. Compare actual Rust/C
HTTP and full task review rows, timestamp/fingerprint/disabled/block/missing,
explicit and saved metadata, model settings and lookup precedence, prompt
including Unicode controls/length and boundary numeric serialization,
timeout/window/early rejection/risk aggregation, usage per reached batch,
transport/inner JSON failure, cancellation, late DB failure (usage retained
but no task review changed). B89 publication continuation's independent
`ensure_approved(force=false)` cache/retry and direct normalized metadata
lifecycle remain to qualify; this task action is force=true. Direct HTTP
gate remains until actual adapter/source/route/raw ingress approval.
