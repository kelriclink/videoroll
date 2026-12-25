# B150 native SAU process owner/observer — source-only draft

Dependency B128/B133 (`e0f5ba634` combined parent). This opt-in noninstallable
source library is not attached to HTTP/Worker or installed executables. Numeric
VR_ENABLE_QUALIFIED_SAU_PROCESS_DRAFT=1 is absent from all repository targets;
all public entry points fail before files/process/credential callbacks. Even an explicitly qualified future caller requires distinct mount and network namespaces. No real
files, media, process, account, credential, network, build/test/PG, push/status or
production action was executed.

Original comparison: rust/src/sau_worker_native_v1.rs media/args/execute,
mark_started and finalize; rust/src/sau_check_native_v1.rs Runtime::from_env,
name/canonical/materialize_account_state/refreshed; deploy/rust-native
videoroll.env.example. Fixed qualified default deployment subset only:
`/opt/social-auto-upload-rust/.venv/bin/sau`, exact cwd and its cookies directory,
DISPLAY=:99 and pinned exact descriptors. Other paths/displays/runtime held.

- Trusted internal operator supplies current claimed metadata and original
  account name exact SHA256 vs B128 claim, stored secret fingerprint and
  independently decoded/canonical credential state, exact immutable task-owned
  video/cover/executable FDs and private runtime directory/lock/containment.
  No concrete operator exists. No HTTP inputs/callbacks may drive this.
- Preflight before committed marker creates only exclusive 0600 nofollow
  account file under checked owned private cookies dir, fsync file+dir, no
  overwrite or arbitrary removal. Reuse original name validation; exact
  platform/upload-video/account/file/title/desc/tags/thumbnail/schedule/headed
  arguments; Unicode trim/description limit/tags (douyin dedupe/lower/4 and
  videoroll skip, others 100), canonical schedule subset, no shell. FD-based
  proc paths stay pinned by owner; actual browser path compatibility and
  content registry/immutability proof remain required. No secret in argv.
- Separate one-use launch only after independently verified committed B128
  durable marker, exact current view/FDs/cookie; launch proof consumed even on final ownership failure, preflight callback never starts.
  Opaque sole-reaper authority absent implementation, default SIGCHLD/no auto-reap and current namespace checked before spawn/signal/reap. Parent blocks signals around _Fork; child resets handlers and unblocks only before exec. Parent creates start barrier and nonblocking CLOEXEC one-byte setup-failure
  pipe; child sets private process group, parent-death SIGKILL, umask, no-new-privs,
  fchdir and exact null stdio, blocks before exec. Exact child containment attach
  and marker revalidation are required before barrier release. Fixed allowlisted
  environment (no DB/API credentials), close_range CLOEXEC prevents inherited
  unrelated FDs, execveat exact executable FD. No stdout/stderr capture (original
  discards both); bounded fixed setup signal only. No raw logs/credentials.
- Original 1..14400s bounded timeout, cancellation, one spawn, WNOWAIT retains
  direct child PID until verified owned-group termination, bounded reap, no
  group signal after reap, independent containment/descendant-cleanup proof
  required. One sole reaper and exact child/PGID/cgroup proof are activation
  requirements, not inferred from PID. If uncertain, retain state and cookie;
  never blind retry, arbitrary signal or cleanup. Terminal observer retrieves
  actual retained result only and never starts browser. Exit0 means submitted,
  not published; nonzero/signal/timeout/setup/interruption remain unknown.
- Success original refreshed state can be valid even unchanged; B128/B133
  explicitly cannot yet apply original conditional account update, so retain
  owned credential file and true refresh indication rather than silently lose
  it or falsely settle. If refresh identity/shape uncertain retain evidence;
  no raw credential output. File replacement never read or removed by this
  draft. Close only after exact ownership/cleanup; uncertainty blocks close.

Remaining activation holds: actual trusted cgroup/process owner, exact single
reaper and no group migration/escape, descriptor path/browser interpreter proof
(including shebang and private runtime executable), exact lock and exclusive
directory operations, real task media hash/registry/selected account resolution,
typed credential canonicalization and allocator wipe, cookie refresh conditional
DB update, timeout for trusted callbacks/setup and cancellation/kill edge,
actual headed/headless runtime dependencies, Unicode/schedule/argv bounds and
actual differential qualification. No real process or provider dispatch.
