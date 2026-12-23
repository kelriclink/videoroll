# Rust/C read precision regression (2026-12-23)

Baseline Rust: existing a829cd4 binary, unchanged Rust source at 9427237.

Reviewed Rust `legacy_contracts.rs::{converted,subtitle_jobs,publish_jobs,read_visible_task,LimitQuery}`,
`publish.rs::has_confirmed_result`, `youtube_meta.rs::{cached,progress}` and `error.rs::AppError`;
the original operation_inbox-backed vr2_jobs view in migration 20261123000023;
frontend tasks API calls for subtitle_jobs, publish_jobs and youtube_download_progress.
Compared C registry, server dispatch and task_read.c SQL, youtube_meta.c progress and cached metadata,
existing youtube_download_progress.py and youtube_metadata.py.

Three registry handlers were unreachable because server.c compared different names. C now
dispatches the exact catalog names. Successful native download ETA is 0, not null;
cached metadata absent returns Rust's specific 404 detail without global error changes.

`read_precision_differential.py` creates an isolated PG18 container with original full migrations,
runs actual Rust and C APIs on random localhost ports, seeds one historical task and runs the 29
read scenarios (including missing task, missing metadata, invalid UUID) plus six nonempty limit
comparisons of converted/publish/subtitle rows. Results: 27 exact, 7 date-format-only
differences (datetime normalization for known date fields preserves actual instant), 1 known
invalid-UUID body/media-type mismatch. Missing task 404 and unauthenticated 401 status checks
pass for affected routes. Nested values' Python types are compared separately. The old
download progress and metadata GET/POST regression scripts also pass on isolated random ports
with offline yt-dlp. Debug build, assertion-enabled download-progress unit and route audit pass.

No schema, frontend, Rust, production, or registry status changes. This sample does not verify
all populated cases, exact error envelopes, authentication variants or persistent DB effects;
no contract_verified claim. Invalid UUID error media type/details and exact UTC formatting
remain different. Mixed/real-platform publish histories require their own differential suite.
