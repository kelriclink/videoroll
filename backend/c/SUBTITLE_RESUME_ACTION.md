# Bodyless subtitle resume admission

Source comparison: Rust `task_manual.rs::resume_subtitle/response`, `legacy_contracts.rs::read_task`,
`media/ffmpeg.rs::latest_asset_key`, `subtitle_resume_v1.rs::prepare/asset_digest/snapshot`,
`scheduler.rs::restart_at_inner/requested_settings_match/insert_job/workflow`,
and `maintenance_publish_timeout_v1.rs::publication_fence`. The existing C
generic subtype admission manufactured an input key even when no video asset
existed, checked it before active replay, used standalone configuration
merging, and constrained/synthesized receipts. The bodyless restart action now
has its own visible-task check, optional raw/legacy checkpoint preparation before
scheduler locks, exact task/owner/status/publication and workflow admission,
nonobject configuration preservation, and real committed-stage receipt.
Plan mode removes stale standalone subtitle/render/selective/publish settings;
no-plan mode preserves these settings while dropping the old plan and explicit
after-render/recovery/internal flags. It returns all real receipt states and
missing stage receipt is 502 after the transaction commits.

The isolated differential `tests/subtitle_resume_action_differential.py` uses
actual canonical authenticated Rust/C API requests and a disposable synthetic
PG/database/storage pair; no Worker, model, decoder, external provider or live
accounts/API. Covers inherited configuration, exact checkpoint pins, rejected
changed bytes, precedence, active replay without raw, ownership and publication
fences, actual receipts, concurrent replay, rollback and a suppressed stage job.
The fixture requires exact binary SHA-256, a distinct loopback-only network namespace,
owned no-network cached PG with private Unix socket and exact container ID/name/label/mount
checks, numeric loopback HTTP without proxy/redirect, bounded response, and traced named
API processes with only owned PostgreSQL connects. Full physical ledger comparisons
normalize only owned IDs and bounded transaction timestamps (including the exact seven-day
Bilibili reference deadline). Invalid persisted Chrono time is a separate safety hold:
Rust can disconnect while C returns 500; both must leave ledgers unchanged and stay healthy.
Cleanup independently stops/reaps both APIs, verifies/removes only the private PG, rehashes
binaries, and retains the isolated fixture root on uncertain cleanup.
## Verified result

Private candidate based on `82b799481a29b350dc1a62fa49c0b1fbe1838c3e`,
reviewed runtime/fixture source before the inventory promotion:
`9ddcd448c2ef25dc2bfb191e7cbcc9826b7b15a74772c9cb127ba231ccd75858`,
stable patch ID `242fa52edcb835a065f99ae9936892e04f00925e`.
The offline Debug C17 `-j1` build `wc_job_A9GP12uuIPFV6j7V` completed
with exit 0, C binary SHA-256
`0db2e24b39aa8ec218f0f706280d32551d1bbd6eea6c3b73b8d6d6916e323ffc`,
original Rust executable SHA-256
`9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`
(built from `8c265a10d8cf5ad646abe5a055201677ab93a3a2`; the subsequent
Rust change is an unrelated appended cfg(test) module). Exact actual
`wc_job_KAmRNKCF3DP5O3yR` exited 0, reporting **37 resume case families**,
including paired canonical HTTP/physical ledger, concurrent replay, rollback,
suppressed postcommit receipt and zero stage claims; one invalid DB Chrono
safety hold is included in the case-family count, not an exact Rust/C response
comparison. Trace and owned cleanup passed, source/binary fences passed,
stderr empty. An independent read-only check then confirmed no owned
fixture root or matching private PG container remained.

The bodyless admission row alone advances from `partial` to `implemented`,
still `inventory_only`; the JSON inventory and corresponding C catalog
entry agree. No claim that the separate downstream subtitle/render Worker
is migrated. Existing global raw ingress normalization remains unqualified;
no new route or auth surface, no production/configuration change, no claim
of whole-route contract verification. The raw-path audit TSV is historical
evidence for its declared baseline and is not regenerated here. Historical
cue parser and storage caps inherited from existing C resume core are not
expanded or exhaustively qualified by this change.
