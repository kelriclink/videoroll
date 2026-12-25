# B155 concrete snapshot operator wiring (source-only)

Base B147 f862c95b / B138 5d7d8d1f / B131 ab631b4d; exact B144 eb724228
cherry-picked as fdc39a8e (CMake only additive merge, all other blobs
unchanged). B109 incremental manifest ledger. This actually binds those
controllers together rather than returning invented callback outcomes.
No normal route, no concrete config/token load, no actual FS/network/
model/process/test/build. All six numeric macro gates must be exactly 1
and absent by default; all three public execution entrypoints additionally
return held from unconditional absent private authority before reading
caller inputs/env or invoking callbacks, even if macros manually defined.
Public flags/FDs/tokens do not authorize. Embedding extra macro; real env write gate, raw
target/auth, config generation, direct transport/no proxy, independent
credential scope and exclusive all-writer/active-user owner proof before
any FS/network action. No reading HF_TOKEN/HUGGING_FACE_HUB_TOKEN here;
only trusted caller-owned token span, explicit bound scope.

Root domain tied to typed plan (Whisper env/default exact root or B138
embedding selected approved root). Independently supplied configured
canonical root lexical components, exact root leaf and pinned descriptor/
dev/inode/mount. Actual read-only openat2 proof from /, no symlink/magic
links/fallback, exact final mount/identity. B144 anchor/root same mount,
private0700, exact preprovisioned lock; all child operations no mount
cross. Root path rechecked after lock, before/after new transport hops and
final inspection/release. Cooperative owner and immutable
config-generation proof still required; no claim against hostile same
UID/root or actual config/credential authority.

Real callback bindings B131: acquire/probe B144; B147 direct plan-bound
manifest (URL exact compare); B131 parsed manifest before stage;
B147 blob open only after exact typed path and generated URL equality,
remaining aggregate budget 512GiB minus previous accepted writes;
read pull bytes with owner verification before/after, ledger cap and
actual writes, fsync close each file (create_new, not overwrite).
Second aggregate count compared to manifest ledger before backup/
promote. B144 exact backup/promote/restore/inspect/stage/backup cleanup
and lock release. Result must be zero-initialized; never overwrite retained transaction or
unknown-null ownership result (including nested embedding result).
No fake success, receipt only after actual complete
controller sequence. B109 stricter <=4096 files, <=65536 chunks and
B147 64KiB pull bound reduce practical snapshot size; not full Rust parity.

Separate retained transaction contains exact B144 owner and B147
stream handle; unknown retains lock/evidence, no further callback
retry. Known failure closes exact owned stream then file, stage cleanup
and restore only B131 confirmed state; no rollback after installed.
Copied bearer wiped after success/failure/retention, retained tx never
borrows plan/context; explicit poison/detach calls clear borrowed cancel
pointers without touching FS/network; a poisoned curl handle may retain its own
credential until future authorized recovery (no unsafe cleanup).
No external caller, proxy/redirect/full wire limits, DB/config,
root-path/owner epoch, active-use exclusion, raw ingress/auth and actual
B138 wrapper integration/build linkage still need independent proof.
No API inventory/production change.
