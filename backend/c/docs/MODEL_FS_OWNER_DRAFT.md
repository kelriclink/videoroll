# B144 shared descriptor filesystem owner (source-only)

Base B131 ab631b4d staging controller; B107 upload, B109 embedding,
B113 deletion and B142 ZIP stream remain separate. Rust root via
SUBTITLE_WHISPER_MODEL_DIR (/models/whisper) or embedding typed root;
actual configured root selection and generation proof belong to caller.
This source uses actual Linux fd-relative operations but no route, caller,
test or macro enables them. No root/lock provisioning, arbitrary path,
network/provider/model or process execution. Explicit absent numeric
VR_WITH_UNQUALIFIED_MODEL_FS_OWNER==1; real write env also required.

Future trusted operator supplies pinned anchor/root fd and exact dev/ino/
mount, exact preprovisioned .vr-model-writer.lock identity, exclusive
cooperative domain for **all** model writers and active model users.
Anchor/root same mount (conservative hold otherwise), root private0700,
lock0600 regular single link owned euid. Open existing lock only via
openat2 NO_XDEV/NO_SYMLINKS/NO_MAGICLINKS/BENEATH, acquire nonblocking
flock on independently opened description and retain throughout.
Repeated fd+named identity and mount validation; no fallback.
Not an atomic defense against hostile same-UID or root writers/mount
changes, hence operator domain proof mandatory. Rust/Python and all
C lanes must actually honor same lock before enabling; no claim currently.

Root probe exact prior dir, fresh random stage under root, all components
bounded and no symlink/mount following. Actual mkdirat+openat2 descriptor
traversal; create_new files, explicit ZIP duplicate overwrite only exact
regular staged file, nlink1; bounded writes, per-file size+fsync file/
parent; root/stage directory durability. No external destination
overwrite. Whole bounded staged tree preflight before backup/promotion. Exact
inode-bound backup move, promote and restore via
renameat2 NOREPLACE and root fsync, no rollback after installed.
Any ambiguous effect poisons owner and retains exact descriptors/lock;
cleanup refuses poisoned owners, no retry. Stage and old-backup removal
only exact token, full bounded non-following preflight then deletion walk,
revalidate child identity before each unlink, confirm directory removed
and fsync. Cleanup uncertainty leaves remaining evidence. Inspect
installed exact tree logical bytes with conservative 512GiB/100k/50-depth
bounds, regular owned single-link files only; stricter than Rust.
30s independent monotonic tree-walk checks (not hard wall interrupt of
blocking FS syscalls); close once on Linux, last lock fd
close releases flock, if close unconfirmed poison no stale fd retry.
No concrete adapter wiring to B131/B142 or B113 owner yet; no production
or API status. This is shared actual filesystem substrate, not a real
operation or proof of safe live activation.
