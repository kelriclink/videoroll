# Private standalone model domain startup proof

Source-only, default-off; never registers the existing shared Rust model
root. The deployment must independently provision a dedicated nonroot
UID/GID, private mount namespace, immutable configured root and exact
lock inode, and exclude *all* uncoordinated writers/readers (including
Rust/native brokers and external provisioning). Root privilege is the
trusted deployment principal; the factory does not infer exclusivity
from filesystem permission bits alone, scan the host for all possible
writers, or treat caller-supplied booleans as authority.

The root supervisor creates a single inherited unnamed AF_UNIX
SOCK_SEQPACKET socketpair, enables SO_PASSCRED on the child receiver before
sending, and remains the child's actual root parent throughout this
domain lifetime. It supplies one exact native fixed ABI offer (header),
SCM_CREDENTIALS of that root parent, and one SCM_RIGHTS message in the
fixed six-fd order: readable anchor/root directories, O_PATH writer-lock
inode, supervisor mount namespace, child mount namespace, shared user
namespace. It supplies the exact root path chosen independently by
immutable startup configuration; the recipient compares byte for byte
rather than taking a request path from the packet. The offer's child and
parent identity, UID/GID and root/lock mount/inode fields are checked
against actual process/fd metadata. The descriptor offer is consumed once,
no general command channel, no arbitrary external path or socket.
SO_PASSPIDFD is explicitly disabled and checked before receive; any
unexpected recognized SCM_PIDFD is consumed/closed only as that exact
kernel fd type, not guessed from unknown ancillary payload bytes.
The peer and per-message credentials must both be the actual root parent;
a live pidfd has to remain valid, including every device-owner admission.

Actual child real/effective/saved UID and GID are equal nonzero, no
supplementary groups, Linux capability sets all zero, no-new-privileges,
non-dumpable. Effective/permitted/inheritable, ambient and bounding capability sets
are all zero. The actual procfs root (PROC_SUPER_MAGIC, root inode1,
mount ID) is pinned and kernel self/thread-self link spellings checked
before resolving numeric task/ns entries without any crossmount. Full
identity UID/GID maps exclude a merely local unprivileged user-namespace
root. Actual thread mount namespace must match received child
namespace and differ from the supervisor namespace; actual user namespace
matches the shared fd. The authenticated root principal supplies the
supervisor namespace evidence and dedicated UID/exclusion guarantee;
this is not a proof against a malicious root administrator. The ancestor
directory is root-owned and not group/world-writable, the model root is
exact child uid/gid mode0700, lock exact mode0600 single-link regular
file. Opened file descriptors, lexical configured path, same mount and
named no-symlink identities are rechecked, no fallback for openat2/statx.

Startup takes a temporary independent exclusive nonblocking flock on
the exact writer-lock inode and performs a bounded read-only directory
scan. Any .vr-model-* (other than the exact lock) or .vr-del-* name means
unfinished stage/spool/backup/quarantine and holds startup. No orphan is
adopted or removed. This is an absence check, **not** durable recovery.
The opaque retained domain can acquire the actual existing SH reader
permit, which pins each model tree and provides the native child FD4
handoff; no mutation entry point accepts the domain in this patch. The
startup owner must keep the capability alive until all admitted child
readers/operations are stopped, reaped and acknowledged, then close it.
On identity uncertainty, retain and quarantine rather than reuse. Every
owned close failure stores the first exact historical fd number and errno
in that poisoned domain, including malformed packet cleanup and temporary
namespace/path/scan/lock evidence. Linux close is never retried by number;
startup returns the poisoned opaque evidence on uncertain cleanup.

The existing source-only delete path can move the exact named model into
a quarantine and fsync it, but its in-memory retained delete owner is
not a persistent journal. The existing snapshot replacement similarly
retains in-memory stage/backup identity; restart has no exact durable
intent/phase reconciliation. Therefore destructive model delete,
overwrite/download and upload gates remain held despite the new reader
factory. First implement a durable intent record bound to root/generation,
operation identity and exact stage/backup/quarantine inode, fsync before
mutation and each phase, and a verified recovery/hold procedure. The
selected embedding settings generation and proxy/transport/credential
authority are additional independent prerequisites for the download
operator. Do not turn existing hard-false public entrypoints into
unconditional true or reuse the actual current deployment authority.
