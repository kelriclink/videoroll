# Native V2 canonical route source map (B254)

B254 code base: `a1706d71539a9cecc2a4804024c021aaedd003bf`. Source-map observation includes later integrated B252 Render → Dubbing `8ea26d48` and B246 staging `e8835b7b`, plus B254 source changes; **not** a runtime, test, HTTP differential, or deployment audit. The 47 protected method/path pairs are from `rust/src/api.rs::router` and its nested routers (assets, realtime, sources, telemetry, parity, RAG, playout, Bilibili subtitles, settings, remote-render admin). Paths below are relative to `/api/v2`. The WebSocket is one GET-upgrade contract. The original 217 service-scoped legacy registry and external render-worker protocol/auth aliases remain separate; do not add these 47 to its denominator.

Flags: **D/H** = bounded end-to-end source draft for the qualified branch, hard-off/not a verified live route; **P/H** = partial source, material business/transport/credential/ownership branch still held; **A/H** = assigned separate source lane not integrated at this snapshot. Every row is **UNVERIFIED** (no new tests in B254). D/H is not an assertion of full Axum/raw-extractor/response-byte/DB differential parity. Source files below live in `backend/c/src/services/` unless explicitly noted.

Pinned classification: **37 D/H, 9 P/H, 1 A/H, 0 newly verified** (47 total).

| # | Method | Canonical path | Source evidence | Scope |
|--:|---|---|---|---|
| 1 | GET | /tasks | v2_task_info_draft.c | D/H |
| 2 | GET | /tasks/{id} | v2_task_info_draft.c | D/H |
| 3 | GET | /tasks/{id}/workflows | v2_workflow_get_draft.c + v2_workflow_read.c (B254) | D/H |
| 4 | POST | /auto/youtube | v2_auto_youtube_draft.c, shared admission | D/H |
| 5 | POST | /workflows/start | v2_workflow_start_draft.c, remote_auto_youtube.c | D/H |
| 6 | GET | /workflows/{id} | v2_workflow_get_draft.c + v2_workflow_read.c (B254) | D/H |
| 7 | GET | /workflows/{id}/jobs | v2_workflow_get_draft.c + v2_workflow_jobs_read.c (B254) | D/H |
| 8 | GET | /workflows/{id}/events | v2_workflow_get_draft.c + workflow_event_read.c (B254) | D/H |
| 9 | POST | /workflows/{id}/pause | v2_workflow_pause_draft.c | D/H |
| 10 | POST | /workflows/{id}/cancel | v2_workflow_cancel_draft.c, task_control.c | D/H |
| 11 | POST | /jobs/{id}/resolve-unknown | v2_publish_unknown_draft.c; reject and standalone nonparallel acceptance source only | P/H |
| 12 | POST | /workflows/{id}/resume | v2_workflow_resume_draft.c | D/H |
| 13 | POST | /jobs/{id}/complete | v2_external_complete_draft.c, scoped replay/fresh settlement (details below) | P/H |
| 14 | GET | /storage/stats | storage_v2_controller_draft.c | D/H |
| 15 | POST | /storage/hold | storage_v2_controller_draft.c | D/H |
| 16 | GET | /tasks/{task_id}/assets | assets_v2_draft.c | D/H |
| 17 | POST | /tasks/{task_id}/assets/upload | B251 raw-stream upload separate active lane; B214 list/download does not cover it | A/H |
| 18 | GET | /assets/{asset_id}/download | assets_v2_draft.c, range/owned descriptor prep; actual streaming handoff held | P/H |
| 19 | WS (GET upgrade) | /ws/events | backend/c/src/http/realtime.c, native handshake/request permit; qualified transport held | P/H |
| 20 | GET | /youtube/sources | v2_youtube_sources_draft.c | D/H |
| 21 | POST | /youtube/sources | v2_youtube_source_mutation_draft.c | D/H |
| 22 | GET | /youtube/sources/{id} | v2_youtube_sources_draft.c | D/H |
| 23 | PATCH | /youtube/sources/{id} | v2_youtube_source_mutation_draft.c | D/H |
| 24 | DELETE | /youtube/sources/{id} | v2_youtube_source_mutation_draft.c | D/H |
| 25 | POST | /youtube/sources/{id}/scan | v2_youtube_manual_scan_draft.inc, v2_youtube_manual_controller_draft.c; external provider owner held | P/H |
| 26 | GET | /queue | v2_telemetry_draft.c | D/H |
| 27 | GET | /tasks/{id}/timeline | v2_telemetry_draft.c, existing workflow/jobs/events cores | P/H |
| 28 | GET | /parity | v2_parity_metadata_draft.c, v2_parity_metadata_generated.inc | D/H |
| 29 | GET | /rag/knowledge | v2_rag_catalog_draft.c | D/H |
| 30 | POST | /rag/knowledge | v2_rag_catalog_draft.c, caller-supplied vector scope | D/H |
| 31 | GET | /rag/knowledge/{id} | v2_rag_catalog_draft.c | D/H |
| 32 | DELETE | /rag/knowledge/{id} | v2_rag_catalog_draft.c | D/H |
| 33 | POST | /rag/search | v2_rag_catalog_draft.c, rag_lexical_score.c, rag_synthetic_rank.c; Unicode/vector/tie qualification | D/H |
| 34 | POST | /rag/embedding | v2_rag_embedding_draft.c, subtitle_remote_models.c one-shot typed transport; external transfer qualification held | P/H |
| 35 | GET | /rag/agents/{id} | v2_rag_catalog_draft.c | D/H |
| 36 | POST | /playout/import | B246 playout_v2_import_draft.inc staging at e8835b7b; transfer/registry/ready remain held | P/H |
| 37 | GET | /playout/links | playout_v2_links_draft.c | D/H |
| 38 | GET | /playout/links/{id} | playout_v2_links_draft.c | D/H |
| 39 | DELETE | /playout/links/{id} | playout_v2_links_draft.c | D/H |
| 40 | GET | /bilibili/subtitles | bili_subtitle_manual_draft.c | D/H |
| 41 | GET | /bilibili/subtitles/{id} | bili_subtitle_manual_draft.c | D/H |
| 42 | POST | /bilibili/subtitles/{id}/resolve | bili_subtitle_manual_draft.c | D/H |
| 43 | GET | /settings | v2_settings_read_draft.c, all 11 sections masked server-side | D/H |
| 44 | GET | /settings/{section} | v2_settings_read_draft.c; narrow earlier RAG read overlaps but not another route | D/H |
| 45 | PUT | /settings/{section} | v2_settings_read_draft.c, rag_settings_v2_draft.c; credential-bearing auto and nested sensitive writes held | P/H |
| 46 | POST | /render/enrollments | v2_render_enrollment_draft.c | D/H |
| 47 | GET | /render/workers | v2_render_workers_draft.c | D/H |

Shared SQL/accessor/telemetry helpers are **not additional endpoints**. B215 RAG settings read/update and B236/B241/B247 generic settings controllers are one path pair each, not duplicates in the 47. Worker-facing render protocols are 14 separate canonical method/path pairs, not the two protected admin paths above. The /api alias does not add 14 new contracts; legacy registry marks all 14 inventory_only, despite existing C dispatch. They remain unverified. B254 adds an endpoint-composition draft for four already-existing projection cores, not four newly discovered SQL implementations. B246 staging is integrated at the later observation baseline; B251 remains an assigned unintegrated lane. Neither represents a completed route. All native hard-off owner/transport admission, actual compile, isolated PostgreSQL/FS/HTTP differential and regression evidence remain to qualify. No formal registry/status promotion follows this map.

## Material remaining branch boundaries at this pinned snapshot

- **External completion**: all-stage exact replay source; fresh Cleanup, manual Download, source recovery, ordinary non-Echo Download → Subtitle; scoped Subtitle structural/no-dynamic → Render; durable ordinary nonparallel Render → Dubbing. Dynamic Echo/profile, parallel Render → Publish, fresh Dubbing/P2 and fresh Publish actual receipt remain held. A source-only replay path is not proof of a fresh settlement path.
- **Unknown publication resolution**: reject plus standalone nonparallel manual acceptance source; other publication aggregates remain held. No automatic retry of an uncertain external publish.
- **YouTube source scan**: manual claim/continuation source does not establish B217 concrete RSS transport/release ACK; actual provider ownership and uncertain handoff remain held.
- **Asset upload / playout import**: B251 raw upload remains assigned/unintegrated; B246 staging is integrated as e8835b7b. Staging alone does not prove transfer, reference registration or ready receipt.
- **Settings, RAG, worker/admin**: model-bearing credentials, transport and raw/executable ownership remain held where qualified variants only are drafted. No real provider call or credential read is implied.

## Separate worker protocol (14 canonical method/path pairs)

Original Rust `remote_render/routes.rs::worker_router`, under `/render-workers/v1`; `/api/render-workers/v1` is an alias of the same set (28 literal nests, not 28 contracts). All 14 exist in the legacy C registry as `implemented`/`inventory_only`, and C dispatch/source exists in `server.c`, `render_management.c`, `worker_claim.c`, `worker_output_upload.c`, `worker_completion.c`, and `worker_failure.c`. Neither registration nor active source is differential verification.

| Method | Relative worker path |
|---|---|
| GET | /protocol |
| POST | /enroll |
| POST | /local-enroll |
| POST | /{worker_id}/heartbeat |
| POST | /{worker_id}/claim |
| POST | /executions/{id}/heartbeat |
| POST | /executions/{id}/progress |
| POST | /executions/{id}/logs |
| GET | /executions/{id}/cancel |
| GET | /executions/{id}/artifacts/{role} |
| GET | /executions/{id}/output |
| POST | /executions/{id}/output |
| POST | /executions/{id}/complete |
| POST | /executions/{id}/fail |
