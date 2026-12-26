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

### Managed shared read permit (source only)

The private owner now has an opaque reader that acquires a separate
open-file-description shared flock on the exact provisioned
`.vr-model-writer.lock` inode used by the exclusive writer. It uses the
same root/parent/mount/uid/mode checks and requires the same independent
all-writer/user scope proof. There is no HTTP constructor, no root/lock
creation and no deployment scope inference. The read permit does not
depend on enabling V1 settings writes. The existing default-off compile
boundary remains unchanged; no writer or reader is activated here.

The reader pins the exact direct-child model directory and performs the
existing bounded read-only tree walk (only regular single-link files and
real directories in the same mount, no symlink/hardlink or unsafe owner
modes) after acquiring the shared lock. It then rechecks the named root,
lock and model inode at every verifier boundary. The immutable managed
root contract must exclude writers that do not participate in this lock;
the reader does not make a writable tree adversarially immutable.
Acquisition cancellation/deadline does not release a live reader after
acquisition. The caller must retain the reader for the full native model
process lifetime, not merely the inference request.

Trusted native launch obtains a CLOEXEC duplicate (fd >= 5) of the same
locked OFD, duplicates it to a reserved child descriptor and ensures the
known executable retains that descriptor across exec until process exit.
No LOCK_UN is issued. Parent releases its launch duplicate and only
releases the reader after positively established no-child/reap and native
lease acknowledgement; on uncertainty it retains the original reader.
This also preserves the lock if the parent dies while an attested child
continues. Such launcher/child proof is a separate requirement, not
established by creating this component. Native model processes must not
write model roots (runtime caches must be separate). Unmanaged Rust
writers/readers and external provisioning remain incompatible with this
authority until explicit deployment isolation or coordinated migration.
