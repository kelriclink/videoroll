# B77 actual canonical V1 realtime WebSocket migration

Base 82b79948. Source: rust/src/realtime.rs, auth.rs, api.rs, system_resources.rs,
subtitle_queue_v1.rs, sau_login_native_v1.rs; migration
20261127000042_realtime_commit_notifications.sql; frontend urls.ts and
deploy/rust-native/nginx.conf. This runtime uses the existing independently
tested realtime_contract, realtime_clock_contract and realtime_login_read
instead of reimplementing their JSON, UUID, origin, DB DTO or clock policy.

The actual V1 backend path /api/v1/ws/events is handled by the existing LWS protocol0 upgrade. Bare /ws/events is only an inventory-relative route, and the actual Rust API returns HTTP404 (observed on the second isolated run before the C binary started). The bare and any unsupported V2 upgrade are rejected as HTTP404 by the C confirm-upgrade callback before 101. Rust also mounts /api/v2/ws/events behind an additional pre-upgrade authorize middleware (HTTP401 without outer token or cookie; inner auth still strictly cookie-only). V2 is outside the V1 inventory and is held explicitly: libwebsockets' synchronous confirm/filter callbacks do not currently have a qualified deferred pre-upgrade DB cookie authorization continuation. Do not use a stale auth cache, block the reactor on DB, accept token alone or return 101 before the outer authorization. Unsupported-route body format is not claimed identical (LWS HTTP error helper). Cookie-only auth uses an off-loop
bounded read-only password-hash query and canonicalized Rust i64 expiry
signing input and strict unpadded base64url MAC; Unicode-blank hash/secret fail closed. No API token, bearer, HMAC service token or forwarded header.
The same-origin check is the existing conservative tested authority parser.
Duplicate/ambiguous headers and LWS-normalized raw path aliases are not
claimed as Rust raw-target parity. The ordinary browser canonical path
still requires the original cookie and same origin.

One dedicated libpq nonblocking LISTEN connection per orchestrator process,
fixed channel and UTF-8, retries after one second, 512 owned notification
ring with explicit Gap on reconnection, malformed input or overflow. No
runtime DB write, new schema or external provider. Per-connection bounded
message assembly (8 KiB UTF-8 text), topics, ready/error/subscribed/resync
and event DTOs reuse the tested core. Pollers separately handle queue,
resources and latest-login snapshots, with bounded copied results and
per-connection subscription/clock gates; no worker accesses an LWS wsi.
Latest login uses one original DB snapshot and guarded public DTO only.
Existing B72 runtime is shared with HTTP resources; its synthetic variant
is the only resource provider used in the test.

Deliberately conservative limits: 64 connections, 16 pending auth jobs,
32 outbound messages / 4 MiB per connection, 5 s stalled send/close,
1 MiB per snapshot, existing qualified JSON/timestamp/authority bounds.
A cancelled session drops its own reference; authentication and sampler
workers are joined/drained before database/resource destruction. DB pool
transport-stall behavior is still inherited from the existing libpq
synchronous pool, not claimed as a new hard network deadline.

Actual test: backend/c/tests/realtime_wire.py under a new
loopback-only net and private mount namespace, with B72 fixture executable
(vr_system_resource_http_fixture) and original Rust executable pinned by
SHA256. Set VIDEOROLL_B77_C_BINARY / VIDEOROLL_B77_C_SHA256,
VIDEOROLL_B77_RUST_BINARY / VIDEOROLL_B77_RUST_SHA256, the matching
VIDEOROLL_RUST_TEST_BINARY (existing helper import), and original parent
VR_RESOURCE_TEST_PARENT_NET / VR_RESOURCE_TEST_PARENT_MNT. Parent agent
owns approved build and isolated PG slots. First isolated run stopped before migrations or API startup when the original directory-UID fence rejected pg18's expected socket directory chown. Exact private container cleanup and absence were independently verified; retained failed root unchanged. The corrected test retains root dev/inode/UID/GID/mode and socket dev/inode, and accepts only the observed postgres UID999/GID0/sticky1775 transition after exact container/label/bind proof. The retry confirmed the genuine bare-path HTTP404 and cleaned up its exact private PG and Rust server; that retry did not start C. The final actual fixture compared the canonical V1 path and bare 404 status, separately recorded original V2 outer auth and C fail-closed hold,
cookie/origin denial, fragmented subscriptions, invalid/oversized
messages, ping/pong/heartbeat, commit/rollback/delete/filter, malformed
NOTIFY and reconnect gap, real queue/latest-login snapshot projections,
B72 synthetic resource event (C-only wire; B72 extracted Rust oracle is separately established, no live Rust telemetry), blocked auth/disconnect, pressure and
health/recovery, Unicode-blank hash/secret and noncanonical MAC denial, exact private PG/root inode ownership/absence and single-attempt process-group stop/trace.
Final reviewed build job wc_job_zWgP8opMfO3sCHew terminal 0, normal C
SHA256 0ec4baa93a91049fb7cbc7ec75286791b11f9718148c59f50fecfbd161a5748e,
separate B72 fixture SHA256 d0d606228952d1fdcff5f67f6e96f5c873bd4dd81dbc3907153623f03cfeba1e,
genuine Rust SHA256 9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d.
Final reviewed actual job wc_job_7bXcvRPFDkgugHA0 terminal 0 on runtime/fixture
diff SHA256 82c533ef5857464eef0f682cde666d9bcdf5c78cd66967c2ce95e264b8326f4a:
Rust and C canonical V1/bare status, cookie/origin/fragments/errors/ping,
commit/rollback/delete/filter/gap/reconnect, queue/login/heartbeat/auth-timeout
passed. C actual synthetic resources event and pressure/health/new upgrade
passed. Exact source/binary fences and independent private PG label/root
absence passed; both earlier failed fixture roots retained unchanged.

Only legacy V1 relative WEBSOCKET /ws/events is promoted to implemented
inventory_only. No new V2 route or contract_verified claim. Raw path
normalization, first-hop/H2/H3/direct ingress, exact unsupported HTTP body,
live resource telemetry and beyond-bound behavior remain unqualified.
No production deployment.
