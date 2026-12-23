# publish_all guard and existing mixed receipt replay (partial)

Source-first: Rust social_publish.rs PublishAllRequest/batch_platforms,
publish_all/manual/SocialPayload::validate, mixed_enabled/mixed_publish,
admit_batch (full admission, downstream media/provider/account/review
preparation, transaction/write paths held), mixed_receipt, original
bilibili_batch_reconcile_v1::keys/target_key, publish_platforms::social_enabled
and outbox_dispatcher::native_only, legacy_contracts::read_task,
api::authorize, original publish_batches/publish_jobs schema and
mixed_publish_isolated.py, sau_publish_isolated.sh and contract_actions
tests. The current frontend single-target submit and existing publish
history remain unchanged.

POST /tasks/{id}/actions/publish_all: typed request, explicit target and
option validation, original mixed opt-in gate. SAU-only preflight reuses
the existing read-only manual guard; all deterministic target failures
produce original aggregate unsuccessful result. If any target requires
actual admission, return explicit 501 before any side effect.

Existing mixed receipt replay under the original task owner row lock
and batch row lock, without new admission, credential, model, file or
network. Canonical request includes the Rust typed defaults and nested
last-key semantics. SHA256 must equal exact durable fingerprint.
Expected target identity is checked before reading job DTO; missing,
duplicate or mismatched targets conflict, and published/submitted count
as confirmed only with a nonempty external ID or URL. Failed, unknown
and unconfirmed terminal receipts remain uncertain, never released or
rewritten. Exact original response fields only; SQL-side bound on
expected targets and aggregate job payload before transfer and a
2MiB response budget. Transaction rolled back after read, no durable
changes. Duplicate platforms/multiple batch rows are held stricter than
the original ambiguous map. Numeric fingerprint input containing real
numbers or negative-zero lexical tokens remains held501 until full
Rust/C number serialization qualification; integer i64/u64 extremes
and nested UTF8/duplicates verified. No request with a new fingerprint
admitted. Typed Serde diagnostic text/array form, oversized/ambiguous
receipts, HTTP framing/raw ingress safety and all external execution
continue to be held; not full contract or production readiness.

Actual paired private no-network PG18 fixture:
```sh
unshare -n -- sh -c 'ip link set lo up; VIDEOROLL_RUST_TEST_BINARY=/path/to/rust-videoroll-v2 python3 backend/c/tests/publish_all_guard_differential.py --fixture-netns'
```

48 pre-edit original responses; final 50 actual paired status/body
cases include all SAU-disabled and mixed gate/refusal states, exact
queued/failed/unknown/unverified/confirmed summary, expected-target
invalid/duplicate/missing/mismatch, changed fingerprint, Unicode nested
signed/unsigned integer extrema and duplicate-last field. Typed syntax
errors compare status/media, not Serde line/column text. Four-way
concurrent same receipt and all snapshots unchanged. Valid new mixed
and eligible SAU admission (synthetic config only, C only) held501;
numeric ambiguous inputs and oversized receipt held unchanged. Actual
Rust API traced in both private modes, one exec and no successful
external connect. No platform/model/credential or worker executed.

Final 51-case replay suite exit 0 adds non-string fingerprint refusal;
SQL bounds fingerprint to an actual 64-byte JSON string and selects at
most two mixed batches (duplicate identity held). Warning-free Debug
build, 217-route audit and download-progress assertions passed.
