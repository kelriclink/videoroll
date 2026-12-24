# Dormant synthetic model snapshot finalization/rollback

Original `rust/src/subtitle_model_download_v1.rs::snapshot_into` shared by
Whisper model download and `subtitle_embedding_v1.rs::download_model`;
frontend `SettingsASRPage.tsx` and `api/translate.ts` expect actual model
installation receipt. C model download preflight stops before filesystem,
synthetic Embedding manifest ledger expressly excludes finalization.
Original captures `exists` before manifest and stream, and requires force
when existing before staging. This fixture starts at synthetically created
fresh staging after that prior qualification, stable abstract captured
exists, and either prior stream completed or injected prior IO error.
No actual model data, filesystem paths or downloads.

Original after stream sync: if prior exists, move old destination to
backup; failure immediately exits and outer attempts staging cleanup.
Promote staging to destination; if fails, best-effort backup restore only
if prior exists, original error preserved, outer staging cleanup attempted.
If promotes, best-effort old backup cleanup (ignored failure), then
asynchronous size inspection join. Late size inspection error is 502
and outer staging cleanup attempted although staging absent; new model
remains installed in ideal virtual tree. Original error mapping from
`error.rs` IO500/Unavailable502. Final original actual name/path/size
receipt intentionally not projected here; ready/status0 is **only** an
internal completed virtual finalization state, not HTTP or a real model
receipt. Original prior-stream errors can be many types; fixture injects
IO only, not full transport/error semantics.

`vr_model_finalize_virtual` operates solely on abstract tokens: dest
(empty/old/new), old backup and new staging presence, attempt bits for
virtual events. Each injected successful operation changes whole token
state; failure leaves it unchanged. No actual rename/remove, paths,
filesystem metadata, destructive operation, size probing, model, host,
credentials/config, transport/network, DB or production route. No real
filesystem partial-delete, race, mount, symlink, cancellation or error
semantics claimed. Previously captured `exists` and stable initial state
are assumptions, not actual disk verification. No route/registry change.
Standalone fixture target only.

Source-extracted Rust exact finalization conditional sequence, best-effort
restore/backup cleanup, inspection error and outer staging cleanup. Only
actual operations replaced with injected virtual token event outcomes;
prior stream failure injected as IO; final size/actual receipt excluded.
All 256 combinations of captured exists, prior stream completion and six
virtual attempt outcomes compare result/state/error including ignored
failure semantics and late inspection error, plus eight explicit invariant
assertions. Run `VIDEOROLL_SERDE_JSON_RLIB=<compatible> python3 -B
backend/c/tests/model_finalize_virtual_differential.py <binary>`.
