# File-backed asset commit and reconciliation

For task upload, YouTube metadata fetch, downloaded covers and remote render
output, sync the file contents before publishing the final name. Sync the
target directory after `renameat`/`linkat` (or after direct creation) and sync
the parent entries for directories created below the configured storage root.
Do not commit the asset transaction if a required sync fails. The configured
storage root itself is provisioned separately.

Use `vr_artifact_commit` after the filesystem work. It consumes the
transaction and maps the existing checked PostgreSQL API to three outcomes:

| Outcome | Request/worker result | Final file |
| --- | --- | --- |
| COMMIT confirmed | Continue to produce the success response | Keep, even if response generation fails |
| Abort confirmed, or COMMIT never sent | Report failure | Remove a newly created, attempt-owned final file |
| COMMIT unconfirmed | Report failure/unknown; do not settle the download job as failed | Keep |

Remote render output uses an execution-scoped filename shared by retries, not
an attempt-owned final path. It remains protected from unlink even on abort;
removing it after releasing the execution lock could delete a retry's output.
Any future orphan cleanup must revalidate the current receipt and the inode
under the execution ownership fence, or first migrate to attempt-owned paths.
Sync and logging do not make an out-of-band unlink safe.

An unknown commit for a new artifact logs `asset_id` and `storage_key`.
Reconcile against the authoritative database by the attempted `assets.id`;
verify `storage_key`, SHA-256 and byte size against the retained file, and
check the matching `storage_objects` and `storage_object_refs` rows. For a
render upload, also check `vr2_render_executions.uploaded_asset_id`. A matching
receipt is already registered: keep the file and do not repeat the registration.
An immediate missing row is **not** evidence of rollback, since the server may
still be processing COMMIT. Investigate absence only after transaction outcome
and ownership are settled; do not perform automatic orphan deletion from a
single point-in-time read. Automated orphan reconciliation is not introduced
by this change.

`backend/c/tests/artifact_commit_semantics.py` runs the actual C upload,
metadata and download paths against isolated PostgreSQL 18. A deferred
trigger either rejects COMMIT or marks its reply for a loopback proxy to drop
only after receiving PostgreSQL's `COMMIT` command tag. The test checks that
confirmed rejection cleans the final file, while a lost response preserves the
file and permits reconciliation by the attempted asset UUID.

Run it with `VIDEOROLL_C_TEST_BINARY` pointing to the built C executable and
`VIDEOROLL_RUST_TEST_BINARY=/bin/false` (required by the shared fixture, but
not executed by this test). The Docker image `pgvector/pgvector:pg18` must be
available locally, along with FFmpeg and FFprobe.
