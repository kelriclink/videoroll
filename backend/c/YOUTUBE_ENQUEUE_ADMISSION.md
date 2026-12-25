# B70: YouTube download enqueue admission

## Scope and original contract

The endpoint POST /api/v1/tasks/{task_id}/actions/youtube_download_enqueue
admits a workflow and returns a queued/completed receipt. It does not perform
the asynchronous download. Its source contract is
`rust/src/legacy_missing_actions_v1.rs::enqueue_youtube_download`,
`legacy_contracts.rs::read_task` and `scheduler.rs::restart_at_inner`,
`insert_job`, `event`, `workflow`, and `recover_missing_download`.
The C handler and admission implementation are in `src/http/server.c` and
`src/services/task_youtube_download.c`.

- Match UUID path extraction and structured eligibility, ownership, legacy
  lease, latest receipt, and exhausted-retry refusals.
- Validate existing source-file metadata without reading media, following
  no symlinks, and preserve existing missing-source recovery proof.
- Preserve original restart precedence (publication fence before active
  generation), exact six-setting equality, non-object configuration,
  operation key, four-attempt policy, workflow/job/task/event writes and
  transaction rollback; no outbox or publication mutation.
- Check actual workflow and persisted job after committing restart. A
  suppressed job insert returns upstream-unavailable 502 after the
  committed workflow, matching Rust's postcommit receipt.
- The original asynchronous Worker execution, actual external download,
  persisted worker retry/settlement and ingress qualification are separate.
  The synchronous download endpoint is not promoted by this work; neither
  production ingress nor the active deployment changes.
- This endpoint is marked implemented in the route inventory (only), because
  admission/receipt is its whole HTTP handler admission/receipt scope. This supersedes the older
  coupled enqueue-plus-Worker partial-status milestone in MIGRATION_PLAN.md;
  the Worker is still a separately tracked partial migration.
  `contract_status` remains `inventory_only`.

## Actual isolated acceptance

Base `b5c1d5e4eeac4871f25acf5d83adb7113e8f98cc`; original Rust source
unchanged. Private C Debug build `wc_job_gjypQ1-D1-eC6uxQ`, terminal 0.
Runtime SHA256:
- C `2dac2cbb3aaa1dc1eb6d5a148edf79ce88fb92553845139150161e7c01b917da`
- Rust HTTP reference `9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`

`tests/youtube_enqueue_http_differential.py` actual private job
`wc_job_ogdmsaW4wk_3-t2x`, terminal 0:
- 44 exact Rust/C HTTP pairs; full physical ledger projection on 42 seeded
  pairs, with refusal/rollback and postcommit receipt checks. Two path
  cases (bad UUID and absent task) compare wire responses. An additional
  unauthenticated response and unchanged task ledger check are separate.
- Three six-way concurrent first admissions (Rust, C, mixed) converge to
  one generation, job and event; repeated requests retain original receipt.
- 14 existing source-recovery admission pairs use the original
  `source_recovery_differential.py` synthetic seed/snapshot cases. No Worker
  or transfer function is called. One live proof pins the source and admits
  a new generation; 13 refused cases remain unchanged.
- One explicitly isolated malformed database timestamp safety hold:
  Rust SQLx/Chrono binary infinity conversion panics and disconnects;
  C safely returns its generic HTTP 500. Both full raw snapshots remain
  unchanged and both health endpoints pass. This is a deliberate safety
  difference, not a claimed exact pair.
- Temporary snapshot defects (missing outbox alias, physical
  `request_json` field name, seven-day Bilibili default deadline normalization,
  initial case count) were fixture-only and corrected before final pass.
  Physical timestamps remain validated, including exact seven-day
  deadline anchoring on new rows, not omitted from the comparison.

Source and binary pre/post hashes, distinct parent/PID1 loopback-only
network namespace, no external routes, local Unix PostgreSQL with
`--network none` and no published ports, exact process exec/connect traces,
owned fixture cleanup and subsequent read-only absence all confirmed.
No account/provider/model, actual media download, Worker startup, production
database, deployment, ingress switch, or full `contract_verified` claim.
