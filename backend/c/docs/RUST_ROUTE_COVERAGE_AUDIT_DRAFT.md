# Rust canonical route coverage audit (source-only)

Audited Rust `453ff18dd156d9f187de0ba4cb5c08a533473597` and C source wave `5dc0f3d6f41eb96a1e69e601d1b48b4d5b024ce7`. This is a source inventory comparison, not test evidence, route activation, or status promotion.

The historical legacy registry has **217 service-scoped rows**, 212 distinct method/path pairs after collapsing shared health paths. It is not a full canonical Rust API inventory. Formal registry counts remain 167 implemented, 31 partial, 19 not started, 0 contract-verified. Do not alter this denominator or status from this audit.

## Matching method

Enumerate literal method/path declarations in `rust/src/legacy_contracts.rs` (core_router and service_router), `rust/src/browser_gateway_v1.rs` (inner routes, legacy_allowed/native_extension), and `rust/src/api.rs` (top-level API V1/V2, auth/realtime/desktop and nests). Expand multi-method routes, retain service prefixes, match each HTTP method independently, canonicalize path parameter names and equivalent wildcard syntax (Rust `{*device_id}` vs legacy `{device_id:path}`), and recognize route_get alias as GET. Browser-gateway inner-only routes are not automatically public. `rust/src/remote_render/routes.rs::worker_router` has 14 canonical route keys; /api/render-workers/v1 is a second nest of the same interface, not fourteen additional unique contracts. Auth and desktop alternate top-level nests are aliases. Health/ready are deployment/service probes, with repeated service rows. SAU (9) and egress (2) standalone are service contracts, not API-v1 aliases. Administrative CLI commands (e.g. P2ResumeUploaded) are not HTTP routes.

The concrete V1 core + gateway-inner + legacy realtime/remote/desktop/auth source declarations are 199 method/path pairs. 21 concrete keys lack a historical registry match; one is inner-only GET /youtube/sources/{id}, not admitted through legacy_allowed or native_extension. Thus 20 genuinely reachable additional Rust-native V1 method/path keys:

| Method | Relative canonical path | C source state at this snapshot |
|---|---|---|
| GET | /bilibili/accounts | Active source, not parity verified |
| GET | /settings/publish/social/health | Active source |
| GET | /subtitle/asr/runtime | Active source |
| GET | /subtitle/agents/videos | Active source |
| GET | /tasks/{id}/publish_jobs/{publish_job_id}/p2 | Active partial |
| GET | /tasks/{id}/social_publish_jobs | Active partial |
| GET | /tasks/{id}/social_publish_jobs/{job_id} | Active partial |
| POST | /bilibili/accounts | Dormant B101/B127 |
| DELETE | /bilibili/accounts/{account_id} | Dormant B111/B127 |
| POST | /bilibili/accounts/{account_id}/check | Dormant B111/B119/B127 |
| GET | /maintenance/storage/cleanup-terminal | Dormant B188 |
| POST | /tasks/{id}/publish_jobs/{publish_job_id}/p2/resolve | Missing at snapshot (B200 draft separate) |
| POST | /tasks/{id}/publish_jobs/{job_id}/sau/resolve | Missing |
| GET | /render-management/local-device-profiles | Pure policy only, no DB/HTTP |
| PUT | /render-management/local-device-profiles | Pure policy only, no DB/HTTP |
| GET | /system/overview | Missing aggregation (not system/resources) |
| PUT | /settings/dubbing/provider | Missing typed handler |
| PUT | /settings/dubbing/batch | Missing typed handler |
| PUT | /settings/dubbing/moss-batch | Missing typed handler |
| PUT | /subtitle/task_queue/pause | Classifier/allowlist only; no actual handler |

V2 native protected inventory is a separate 47 method/path set (including WS; tasks/workflows/storage/assets, YouTube, telemetry/parity, RAG, playout, Bili subtitles, settings and native render admin). It must not be merged into the historical 217 denominator.

Front-end cross-check: `src/web/src/api/renderManagement.ts:62,66,67` calls system overview and local-device profiles; `src/web/src/components/AgentMonitorPanel.tsx:86` agent videos; `src/web/src/pages/RenderQueuePage.tsx:188` queue pause; `SettingsASRPage.tsx:235` ASR runtime; `SettingsStoragePage.tsx:46` terminal cleanup; `SettingsYouDubPage.tsx:57,88` dubbing settings. The frontend preview base /rust-v2/api/v1 in urls.ts is a deployment prefix, not a new API contract.

## Recommended next substantive source migration

- Queue pause: exact typed deny_unknown_fields paused bool; scheduler global pause advisory lock, authoritative committed setting and readback; hard-off raw/auth/effect owner until qualification.
- Local device profiles: reuse existing pure C policy and Rust `media/render_devices.rs:99–122` app.settings advisory key, expected i32 version CAS and default/configured profile projection; trusted capacity observer remains held.
- System overview: typed SQL aggregation and capacity/service observer without pretending system/resources is equivalent.
- P2/SAU resolve: separate exact receipt/owner validation; no invented publication/remote retry.
- Provider/batch/MOSS settings: separate typed native control; no runtime/process/credential access before qualification.

All source-only work remains outside verified status; actual builds, HTTP contract/differential evidence, isolation and producer/worker ownership qualification are deferred.
