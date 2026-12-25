# B131 locked snapshot staging controller (source-only)

Base B112 3e25a859. Explicit future dependency B109 227370af incremental
typed manifest ledger (current <=4096 files, <=65536 chunks, <=2MiB
manifest envelope; Rust allows 100000 files and 512GiB; do not claim full
bounds). This source calls existing B112 plan-bound canonical official HF
URL generator and B109 ledger after independently qualified effect
callbacks. B109 synthetic wrapper remains unchanged. Embedding root/name
selection needs separate typed plan adapter; this implementation accepts
only the opaque Whisper plan. B107 upload155053b2 and B113 deletef8216b7d
must join one real root/name writer lock protocol before activation. The
new boolean is a trusted bootstrap proof, not user input; no target
defines VR_WITH_UNQUALIFIED_SNAPSHOT_STAGING==1, no route calls it.

Rust subtitle_model_download_v1::snapshot_into source order:
exclusive qualified root/name lock -> root/probe existing/force reject
-> exact plan-bound manifest (settings/proxy/token still operator held)
-> typed sibling decode -> fresh stage -> next path and declared-size
check -> upstream response -> create_new staged file -> stream bounded bytes
and check actual size/overflow BEFORE write -> sync_all and close each file
-> old backup move -> stage promote -> restore only if promotion proved
not to move -> cleanup -> actual dir_bytes -> release lock. No fake data
or successful receipt from injected boolean manifest alone; future concrete
adapter must supply owned stream bytes and confirm every exact effect.
Use B109's qualified ledger, not its synthetic composition finalizer.
Stricter bounded memory, chunk count, exact promoted-size vs ledger, and
confirmed cleanup constraints deliberately remain limited.

Each effect consumes one opaque operator transaction/root authority;
DONE is confirmed exact effect, NO_EFFECT proves unchanged/no partial
effect, UNCERTAIN or malformed combination retains whole transaction,
including writer lock, without further operation. File/stream cleanup only
if earlier effects known, then restore exact backup only if new stage
known not moved, stage removal only exact owned staging. If cleanup or
release cannot be confirmed, ownership is retained and no success. Caller
must retain even unknown null token and poison exclusive owner domain;
this result is not automated retry/recovery authority. Confirmed
promotion never rolled back after inspection/cancel/backup cleanup
failure. Best-effort Rust backup/restore cleanup is conservatively held.

No actual file, network, credential, process, model, DB, build or test
execution; no API status. Concrete operator must qualify exact root fd,
component nofollow, mount/device/inode, fresh unique marker, locked
generation, no-replace rename, sync/directory durability, no external
writer or active model replacement, exact recursive bounded removal,
owner epoch/poison and process lifetime, shared B107/B113 locking, raw
ingress/auth/config gating, proxy/TLS/DNS/credential origin/redirect
transport, per callback deadline and cleanup cancellation independence.
No direct HF body adapter/redirect or filesystem mutation is activated.
