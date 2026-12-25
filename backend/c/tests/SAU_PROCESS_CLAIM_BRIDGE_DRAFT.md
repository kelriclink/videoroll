# B175 native SAU observed process and conditional refreshed credential — source only

Parent B150 `05dd2b07` (B128/B133 `e0f5ba63` and B106/B124 ancestral).
Independent numeric VR_ENABLE_QUALIFIED_SAU_PROCESS_BRIDGE=1 absent from all
targets and separate registry authorities hard-false in new bridge, internal
claim/settle, canonical and process refresh consumers even if macro manually
enabled. New opt-in noninstallable target only. No actual DB or process,
credential lookup, file/media read, provider/Worker, build/test/PG/push/status.

Source comparison rust/src/sau_worker_native_v1.rs PublishConfig, claim,
media/args, mark_started, execute, finalize; rust/src/sau_check_native_v1.rs
Runtime/canonical/materialize_account_state/refreshed; secret_compat original
dbplain. Existing B106 claim, B128 observed finish, B150 process and old pure
canonical test entry semantics remain in place; new optional internal hooks
always NULL for existing callers.

- Actual native enable/check vs excluded legacy browser-outbox flags, private
  synthetic marker and namespace, independent exclusive actor/lock/runtime/
  reaper/containment operator required (not supplied). B106's exact original
  claim writes all three ledgers; internal capture hook for valid account in
  same transaction (B128 xmin proof before commit), invalid-account uses
  existing before-start settlement; empty/ack separate. No new broad claim.
- Actual source-owned selected row current task/account/rotation/name/stored
  secret/metadata SHA/lease+remaining time and login fence, only selected row
  material projected. Original raw stored credential bytes match captured hash,
  retained locally through settlement for exact original CAS, never exposed in
  any DTO. Decode existing dbplain/Fernet compatible source, qualified original
  canonical storage state (integer subset, sorted object fields, missing origins
  default []; private borrowed consumer uses reviewed existing canonical source
  with wiping parser arena/output; existing synthetic digest API unchanged).
  Strict recognized v2 key+canonical exact task owner, original raw/final/dubbed
  or cover kind and live registry/ref; anchored no-follow actual FD, stream
  hash/size and identity. Missing/unqualified legacy/ambiguous forms held.
- B150 actual exact argv and exclusive cookie file preflight; operator supplies
  verified fixed runtime descriptors and retains private directory lock. B128
  commits irreversible marker before exact B150 launch, no blind retry if
  marker failed/ambiguous; current triple ledger/remaining lease/account
  verification before exec. B150 exact child/reaper/containment and terminal
  observer, no alternate browser dispatch. Known earlier failed material preflight can close owned cookie before
  existing B106 before-start settlement; B150 post-material argv/cookie
  exact error category held rather than guessed. Exact started fence
  remains. Observed exit0 is submitted/unverified; batch B133 aggregate
  may demote to unknown. No external ID fabricated.
- Original success refresh: B150 records actual terminal cookie SHA and
  retains owned FD/inode; private one-use consumer re-reads exact same
  stable owned file/hash, canonicalizes and prefixes original dbplain:v1:,
  synchronous borrowed callback (no raw credential output). B128 new
  independently gated optional hook only for genuine clean exit0 with
  refreshed flag; exact observed publication job receipt written first,
  then original conditional UPDATE accounts WHERE same original raw
  secrets_encrypted, rotated_at (nullable), active and valid. Zero rows
  permitted (account changed), never overwrite newer data or rotation/
  updated_at. Same transaction as inbox/outbox/task/batch; any failure
  rolls back. Opaque post-commit one-use proof minted only after confirmed
  commit; only then recheck exact terminal cookie hash and clean original owned cookie, no cleanup
  on ambiguous commit. Existing B128 observer path with NULL hook still
  holds refreshed credentials. No separate update transaction.
- On unresolved child/cookie/receipt cleanup, heap owner and exact process
  context retained (no dangling stack callback), raw original/decoded/
  canonical buffers wiped. No automatic retry; trusted runtime context
  must remain alive until explicit reconciliation; retained close only
  already-disposable proof. Distinct observed settlement vs committed
  cleanup retained vs unknown retained, never platform publication.

Still held: trusted registry capability issuer, real private runtime/actor
lock/reaper proof and descriptor/media/cookie exclusivity, root/timeout/display
configuration qualification, source ownership/legacy and float canonicalization,
actual libpq/secret allocator wipe and MD5/hash semantics, actual process/cookie
refresh replacement inode and invalid refresh shape, exact nonretry durable
retained-reconciliation workflow, actual stale-owner/canceled/generation,
batch and rollback differential tests. No activation or claim completion.
