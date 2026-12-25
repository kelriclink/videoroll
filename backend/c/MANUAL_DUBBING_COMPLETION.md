# Manual dubbing admission completion (B83)

Source-first scope: `rust/src/task_manual.rs::DubbingPayload/manual_dubbing/response`,
`legacy_contracts::read_task`, `scheduler::restart_dubbing/restart_at_inner/workflow`,
`media::dubbing::{configured,echo_selected}`, original storage/read and MOSS
installation proof, and existing C manual admission. Reuse B81's reviewed
single-P1 typed receipt/blockers and postcommit stage receipt; no duplicated
publication proof SQL, no new external operation or append intent.

The existing request validation, latest subtitle/raw ownership and original
read proof still precede scheduler admission. Task Chrono guard precedes
provider checks. Under the task lock the manual operation-key replay is
checked before new-generation status/publication guards. New PUBLISHED
admission requires B81 single confirmed native P1 and no blocker. Object
configuration is reset to the exact manual request and key, auto_dub_p2,
dubbing enabled without provider, no auto-publish, pinned P1, explicit selected
Echo flag when applicable, and **post_publish_auto_append=false regardless
of previous value**. Nonobject configuration survives. The task remains
published, clears errors, and one workflow/inbox/event commits atomically.
Ordinary admission unchanged; the shared postcommit receipt checks timestamp,
then real stage job; a missing job is a committed 502, not a fresh retry.

`manual_dubbing_completion_differential.py` imports reviewed B81 private
PG/API ownership, trace and physical projection helpers. It uses the exact
Rust/C binaries, private no-network PG and loopback only, distinct storage
roots, marker files and sparse MOSS metadata only; no executable model,
worker, provider traffic, real media/account, append or publication dispatch.
The existing 1024-byte C storage key plus 255-byte operation key and fixed
other request values makes the Rust 64KiB override bound unreachable for
admitted C requests; longer original storage keys and extractor/envelope
bounds remain holds. Full WorkflowInfo extreme JSONB reconstruction and
noncanonical/invalid persisted JSON remain separate holds; invalid Chrono
C500 vs Rust panic/disconnect is tested as safety hold, not exact parity.
The first private fixture attempt stopped before any API or migration SQL:
the cached PostgreSQL entrypoint exposed a transient socket ownership/mode
tuple before its final state. Exact owned PG/API/root absence was separately
verified. The B83-only StartupOwnedPG observes only the same owned root,
socket inode, container ID/name/label/network/sole RW bind, with at most ten
observations and a monotonic five-second check between observations, for final uid999/gid0/mode1775 in the first inherited init inspect, then
rechecks through unchanged B81 strict inspection. No intermediate state is
accepted for Docker exec, SQL, health or cleanup. Ordinary SQL remains strict
final; uncertain failed startup retains the original cleanup fences. B81
helper itself is unchanged from the independently reviewed startup argv fix.
## Verified result

Private base `3a150b5d6ac2a578a309a224bc1d068cbc1e1c4f`.
Independently reviewed runtime/initial fixture source SHA-256
`704ee32e0339848387d561e7048c514289e659346eb6d6cddae4788a14b2736b`.
Offline Debug C17 -j1 build `wc_job_1zH241HOtlY1Tcm0` terminal0, both fixture
AST checks and 217-route inventory audit passed. C binary SHA-256
`8c6ba477f5ad46ddbfbfeb3fc255b75bc8268fb18bdf71b76d41b0b7ca4e45ed`,
original Rust SHA-256
`9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`.
The independently reviewed B81 fixture-only argv correction was transferred
exactly; its source and the B83-local socket startup fix did not change the
built runtime. The first actual `wc_job_Jc5jPFZfAkn_Ed-r` stopped on that
socket startup identity, before API/migration cases; separate exact private
PG/root/API absence verified.

Final actual source SHA-256
`bf32037bcc1a44c9f93b489bc55c9bbb3231adf058657ab2e58caa22b1c150f7`,
stable patch `c25a99d6052d23bdb53008ed547e39cbee0feb39`.
Actual isolated `wc_job_Ou_F8m5C9E8AsdCR` terminal0, stderr empty:

* Typed extraction, model/operation semantics, MIME/auth, disabled backend.
* Ordinary and postpublication exact normalized physical ledger, latest
  original source and operation replay; manual admission never auto-appends.
* Typed P1 and duplicate/append/social/publish/active blockers, ordinary
  ownership/legacy/latest refusals, transactional rollback, committed missing
  receipt and cross-runtime concurrency.
* Two invalid persisted DB Chrono safety holds (task and workflow):
  original panic/disconnect versus C500; both unchanged ledger and healthy.
  These are **not exact response parity**.
* Explicit Echo ordinary/postpublication exact configuration; no Worker
  claims or dispatch. Synthetic sparse MOSS metadata, no model execution.

Exact source/binary/borrowed helper pre/post fences, isolated resources,
owned cleanup and trace checks passed. Separate read-only absence proof
confirmed the exact private PG ID/label, fixture root and API processes gone.

The sole V1 relative `POST /tasks/{task_id}/actions/dubbing` row advances
partial→implemented in the legacy JSON inventory and generated C, still
inventory_only. This is durable admission only, not Worker execution,
live model/provider/media/account operation, actual append or publication
dispatch. Raw ingress/aliases, extreme persisted JSON/Chrono/envelope bounds,
and whole-contract parity remain separately held. No production deployment.
