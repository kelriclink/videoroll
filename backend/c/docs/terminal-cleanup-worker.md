# Scheduled terminal-task storage cleanup

`videoroll-c terminal-cleanup-worker` polls every 15 seconds; `videoroll-c terminal-cleanup-tick` checks once. Both commands do nothing by default. Enable both `VIDEOROLL_V2_ALLOW_V1_TERMINAL_CLEANUP=true` and `VIDEOROLL_V2_ALLOW_V1_SCHEDULED_CLEANUP=true` only after retiring the Python retention worker. The tick respects the persisted schedule; it is not a force-delete command.

- `STORAGE_CLEANUP_SCAN_LIMIT`: default 128, clamped to 128–1024.
- `STORAGE_CLEANUP_INTERVAL_SECONDS`: default 3600, clamped to 60–86400. This is time between due pages, not the worker's poll period.
- `FAILED_TASK_RESOURCE_RETENTION_HOURS`: default 48 hours, clamped to 1 hour–3650 days.
- `app_settings['storage.retention'].asset_ttl_days`: a positive JSON integer enables age-based cleanup for published and non-resumable canceled tasks; defaults to 0 (retain).

The worker shares the manual cleanup lease at `app_settings['orchestrator.storage_resource_cleanup']`. It uses Rust's `rust_scan_after_at`, `rust_scan_after_id`, and `rust_scan_next_due_at` fields on that row, preserving unrelated fields. A page visits eligible tasks in ascending `(updated_at, id)` order, strictly after the checkpoint, and stops after at most 32 tasks with removals. On exhaustion the cursor resets; the next due page starts from the beginning, so temporarily pinned tasks can be revisited. Start only one worker implementation during cutover when possible; competing Rust/C or manual cleanup processes use the same lease, and the due time is rechecked after acquisition.

Only canonical old-layout task keys are eligible. The cleanup transaction rechecks the locked task and retention settings, uses the existing reference fence, and retains active or publication-blocked resources, newer replacement files, shared keys, registry entries/references, and anything in the pending-delete queue. Recent/unsafe files retain their database rows. Eligible files use the existing C manual cleanup staging and recovery protocol. The worker does not perform pending-delete retries, native registry GC, or YouDub cache cleanup; those are separate from the Rust cursor scan too.

With the backend built and Docker's `pgvector/pgvector:pg18` image cached, run:

```sh
python3 backend/c/tests/terminal_cleanup_scan_isolated.py
```

The test creates a disposable PG18 database and temporary storage directory; `VIDEOROLL_C_TEST_BINARY` can point to a non-default build.
