# B91 terminal storage and workdir cleanup source draft

Reference: Rust maintenance_terminal_storage_v1.rs and maintenance_workdir_v1.rs; compared against C terminal_pending.c, terminal_native.c and workdir_maintenance.c. Neither HTTP route is enabled or inventory-promoted. No build, fixture, deletion, database access or deployment was performed for this source-only batch.

The default-OFF VR_WITH_MAINTENANCE_CLEANUP_FIXTURE_TEST CMake option exposes an EXCLUDE_FROM_ALL, noninstallable fixture executable only; no production backend or Worker includes these objects. The default executable argument path only exercises synthetic receipt projection; explicit owned-fs now checks refusal of bare root mint/stage/finalize (B179). It is not qualified or authorized for execution.

## Migrated source

- Bounded terminal keyset page (128), terminal/status/stop and active producer exclusions, original parent task lock, locked asset/subtitle rows, union of explicit/owned orphan and live native objects, maximum 1000 deduplicated keys, table NOWAIT reference snapshot, native batch target/current latest outcome and 24-hour gate, and legacy/native reference classification.
- Fixture-only Unix PostgreSQL marker and exact cleanup lease ownership. Per-task normal transaction shapes the admitted object/row changes, stages exact owned files first, deletes matching asset/subtitle rows and unattached native refs, updates the native object state, then commits. Before a failed commit attempt, rollback restores previously staged names without replacement. Unknown commit outcome retains quarantine untouched; confirmed commit alone allows finalization. The pending-delete ledger source is separately guarded by the synthetic marker, owner lease and known original task key; ambiguous failures retain instead of inventing pending records.
- Descriptor-based operator-bound private root/mount/identity verification, bounded walk, no symlinks/hardlinks/special-file opens or traversal, same-mount checks, fingerprint, no-replace quarantine staging, exact rollback/finalization. No configured production root can be selected. A post-rename identity mismatch or uncertain restore preserves the staging evidence.
- Workdir consumes the existing scanner and cleanup lease, exact candidate recheck, before/after scan, same operator-bound staging and finalization; receipt cap counts 50 successful deletions and preserves ordered paths, saturating bytes and errors. The draft includes source-only pure receipt and explicit owned-root smoke cases.

## Unqualified and blocked

The existing migration plan has an actual cross-runtime counterexample: the Rust restart producer can insert a new active workflow while the C cleanup lease and claim advisory lock are held, and a legacy operation with NULL task_id can evade the proposed per-task ownership fence. Thus neither operator opt-in nor a snapshot/fingerprint is authority to delete real data. The production gate fails closed regardless of opt-in; HTTP dispatch and production storage integration remain disabled.

Before production, every producer (Rust/C/legacy/native) must cooperate with an atomic task/workdir ownership fence; prove raw ingress and auth; qualify the B179 durable quarantine journal and add crash recovery and same-UID ancestor replacement proof; integrate original outer terminal scan 20,000/32-task limits and progress, native attached receipt retirement and YouDub cache branch; reconcile original missing/pending failure semantics and exact errors; prove isolated original Rust/C wire transactions and replay/crash/rollback/full ledgers with an independently reviewed wrapper. The wrapper must prove private recursively nonpropagating mount and no-route network namespaces, exact owned roots and PostgreSQL identity, all stopped groups/cleanup, retain uncertainty. No production parity or contract verification is claimed.


## B179 dormant operator binding and rollback journal

References: original terminal/workdir lease, scan, unsafe/reference recheck, native manual retirement and cleanup paths; physical pipeline_runs/operation_inbox mappings in migration SQL; existing C B91 plan/receipt, workdir classifier and lease helpers.

- No authority issuer exists. The hard-disabled qualified root operator requires the exact opaque registered authority, current process/thread and distinct private mount/net namespace identities, independently owned absolute root and preexisting empty quarantine in the same mount, exclusive producer/root/DB ownership, private Unix PostgreSQL system identifier and exact marker. Neither marker, caller path, environment nor boolean input can authorize execution. A former generated-root helper refuses before effects.
- Hard-off terminal and workdir controllers check exact scope/DB/lease, then acquire fixed physical-table SHARE ROW EXCLUSIVE NOWAIT locks and repeat the global active producer/no other client checks. This is intentionally conservative: NULL-task active operation and any active workflow or relevant producer hold the operation. A maintenance supervisor must independently prove no background writer, external root/process or new DB client; relation locks alone are not a filesystem fence.
- The same transaction holds lease row and task/reference/candidate proofs while staging. Workdir repeats exact disk classifier before staging using the existing transaction, not a borrowed pool snapshot. A root-bound scope tracks every live lease, owned transaction, staged descriptor and commit outcome. Pre-commit failure restores prior stages in reverse order before rollback; unknown commit or uncertain file effect retains ownership and holds all later mutation/release.
- Journals use exclusive no-follow named descriptor identity, fsync prior to rename, root/parent/object inode+mount and exact key/lease/system identity, allocation and metadata-tree fingerprint (not full media-content hash), no-replace rename, directory synchronization, and durable staged/restore/commit/delete/finalized phases. A failed rename is only recorded as aborted if original name/identity and quarantine absence are re-proven. Confirmed database commit alone permits finalization. Partial final deletion or any uncertain identity/sync retains the exact journal and pinned descriptors. Scope close refuses retained evidence/active transactions or leases; a new binder refuses a nonempty quarantine. Journal recovery is not yet implemented and requires a separate read-only recovery/verified DB outcome operator. No actual root/file mutation, deletion, database, build, test or deployment has been executed.
- Production gates, HTTP activation and route inventory remain unchanged. Original full outer terminal 20k/32-task progress, missing/pending failure semantics, YouDub cache and attached receipt retirement, cross-runtime producer cooperation and actual Rust/C differential qualification are still held. Even isolated synthetic qualification requires independently owned private DB/container/label/socket, recursively private mount/no-route net, exact root and all producer/process absence, and reviewed journal/crash/rollback/cleanup proof. No marker-only or generated-root execution.


## Qualified workdir zero-candidate HTTP subset (source only)

Rust post_cleanup is State-only, checks exact 1/true allow flag, acquires the
shared app_settings row lease, scans and iterates only initial reclaimable
entries, then scans again and releases (release failure takes priority).
The C deferred authenticated POST now uses the same lease acquisition,
initial real read-only report, an O(n) check of every initial reclaimable
flag and aggregate count, and a second real report only if the original
iteration would be empty. A successful response is the actual after report;
no fake receipt, no path supplied by the client, no unlink/rename/staging.
If the initial scan identifies any reclaimable entry, return 501 with no
file changes and exact conditional owner release. Live existing owner is
409; disabled gate remains the original 409. An unconfirmed release returns
500 instead of a success, and replacing the owner cannot clear the new
owner's lease. Changed initial non-reclaimable entries may appear in the
after report exactly as Rust allows; they have not been deleted.

The positive subset is partial/inventory_only; actual deletion, raw
ingress breadth, worker ownership and qualified private quarantine remain
held. The deferred source fixture extends workdir_cleanup_lock_differential
with real Rust/C empty/recent no-op comparisons, live owner conflict and
aged C-only canary hold. Its longstanding external process/PG wrapper
must independently clear fixture ownership review before execution.
No compile, test, actual DB/source cleanup or production call performed.
