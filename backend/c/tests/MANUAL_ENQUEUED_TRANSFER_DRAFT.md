# B187 manual-enqueued native download source draft

Rust source: `legacy_missing_actions_v1::enqueue_youtube_download` admits manual async,
`scheduler.rs` claims pending/expired jobs and applies attempt/lease/circuit
budget; `executor.rs::execute` invokes `ingest.rs::download_youtube` for Download.
Ingest checks source URL, latest raw ownership and actual bytes, probes existing
asset duration or recovers/downloads raw and metadata/cover, hashes/probes,
checks historical checksum/size and links the old key without overwrite,
registers storage and raw asset. Scheduler handles the manual terminal
workflow and does not enqueue subtitle. Source recovery is a separate path (B181).

Existing C ordinary/recovery scoped worker can acquire; manual-enqueued scope
only reuses a present proven raw. New dormant transfer scope uses the same
ordinary worker lifecycle with manual flags and one existing admission fence,
not a synchronous endpoint, not a second claim, and no subtitle advance.
The new claim allows exact no-raw or immutable latest raw id/key/nullable
digest/size/URL, with unique same key, generation, pause, concurrency,
legacy operation conflict, normal lease/attempt and claimed event proof.
Boundaries recheck source/flags/lease and exact raw presence. Reuse old scope
by logical equivalent SQL. Normal transfer and recovery already share bounded
media/probe/progress/metadata and historical no-overwrite logic; preserve old
manual reuse, ordinary, recovery and sync callers. New final receipt additionally
requires exact job result, task status, terminal manual flow/no subtitle,
latest raw and live storage/ref when relevant, and both events before commit.
On unknown commit retain linked cover and return held; no second settlement.

This is source only, NOT built, tested, or enabled. Both entry and claim have
constant-false independently qualified native owner gate before database,
filesystem, configuration access or process/network. No CLI, HTTP, Worker
caller, real media or external requests. The future native owner must
qualify actual provider containment and credentials, precise heartbeat and
scope during child transfer/metadata, physical file and DB commit race,
unknown claim response, owner/replay/rollback proof, error and malformed
historical input semantics. The current no-overwrite policy intentionally
holds some empty/unsafe historical paths and unsupported topology; no parity
claim. Actual tests must compare original Rust with isolated owned fixture
for present, fresh, absent old key, historical size null, digest mismatch,
checkpoint, pause/defer/failure, lease change/replay, operation conflicts,
affected-row suppression and lost commit; no production provider.
