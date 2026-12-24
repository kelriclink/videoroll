# Native realtime protocol stages (not a live WebSocket route)

Original sources: rust/src/realtime.rs (router/ws/allowed_origin,
valid_topic/parse_topics/decode_change, listen_commits/serve and
realtime tests), rust/src/auth.rs request_authenticated/cookie parser/
password hash, rust/tests/contract_parity_64.py WebSocket handshake
probe, rust/tests/sau_login_realtime_isolated.py, frontend
src/web/src/lib/RealtimeProvider.tsx, realtimeContext.ts, urls.ts,
deploy/rust-native/nginx.conf /api/ws rewrite. Original WS upgrades
even on invalid origin/auth then closes4403 before4401, checks
scheme/host/effective port and admin session cookie, ignores query
for authentication. Ready UUID, heartbeat seconds20; client text
max8192 -> close1009, binary ignored, malformed JSON error, pong
silent, subscription max32 trimmed exact topic set returned sorted,
newly added topics marked dirty for snapshot. Frontend sends union
subscriptions on ready, reconnect fallback resync, 45s stale close,
4401 reload/4403 offline, reconnect backoff.

Original one PG LISTEN connection per API process, bounded broadcast
512, malformed NOTIFY/connection gap/lag causes all current topics
dirty, committed events only, deleted task immediate targeted
task.deleted event then dirty/resync. Flush800ms, resource3s, queue20s
(with immediate first poll when subscribed), login2s with last value
per platform and reset when publishing added/removed, send timeout5s.
WS raw path/headers/gateway trust not resolved in installed LWS.
Do not activate route until real auth, SQL LISTEN/commit/rollback/
reconnect, source snapshot parity, client lifecycle/limits/backpressure,
raw handshake path/framing and production ingress review all pass.

## Stage 1: offline codec/state only

OFF-default VR_WITH_REALTIME_CONTRACT_TEST builds noninstalled
vr_realtime_contract_test. No DB/socket/WS/timer or live auth.
Native yyjson/ICU, libcurl URL parser only (no transport):
- Fixed 32 topics, each up to 50 bytes (task: plus UUID URN).
  UUID accepts original canonical, simple, braces, ASCII case
  insensitive urn:uuid: and preserves exact topic spelling/case
  (not canonicalizing subscription keys); canonicalizes only
  task.deleted entity UUID as original serialization. Rust whitespace
  trimmed via ICU, exact dedup, sorted ack/resync, duplicate JSON key
  last matches serde Value; 8192 byte cap before parse, bounded
  nesting (127 containers, original recursion limit).
- Dirty set kept subset of current topics, bounded32. Original
  retains removed dirty topics until flush but filters current topics;
  removing such dirty entry immediately is observable equivalent
  because every re-addition marks topic dirty. Gap/Lagged injected
  as dirty current; invalid/empty notification same gap; matching
  task.deleted event immediate, then resync. Original HashSet
  produces nondeterministic event topics order; only that array
  normalized for comparison, ack/resync exact sorted.
- Ready/heartbeat/resync/error/event envelopes with synthetic fixed
  UUID/timestamp and injected resource/queue/login JSON. Publishing
  clear-login boolean computed from original subscription transition.
  Separate offline login cache now matches the original per-platform
  Value comparison/order and acknowledges a row only after successful
  synthetic send; absent rows retain the previous value. Bounded,
  already-projected unique-platform/key DTO input only (36 exact
  source-extracted Rust oracle cases, 7 conservative no-effect holds).
  Not integrated with WS fixture, SQL or periodic timing. Resource
  envelope previously independently verified in
  SYSTEM_RESOURCES_PLAN; no live resource sampling.
- Origin uses strict ASCII HTTP(S), no raw whitespace/control/percent,
  userinfo/query/fragment/dot-normalized path, numeric valid port.
  Compare untouched Host hostname/effective port, not reparse Host
  as normalizing URL (would wrongly equate 127.1 vs 127.0.0.1).
  Require origin hostname itself not canonicalized to something
  else. Conservative 9 exact documented stricter refusals: invalid
  Host port text/empty, dot paths, leading space, percent escaped
  host, Host userinfo, alternative numeric IPv4 and expanded IPv6
  normalized by original WHATWG parser. No weaker result in tested
  vectors. Header occurrence/length/raw NUL verification remains
  separate mandatory handshake boundary.

Actual source-extracted Rust valid_topic/parse_topics/decode_change/
allowed_origin and deterministic projection of original serve
transition/event expressions vs native C 162 exact observable
vectors + 9 explicit original-allowed conservative C origin denies.
Includes 80 replacements of 32 unique task UUID topics, gap/reset,
invalid JSON/depth/duplicates/UTF8 scalar whitespace and exact
8192/8193 limits, notification deletion, sorted resync and snapshot
JSON. ASan/UBSan/LSan adapter/harness linked vendor prebuilt pass;
full build, production binary no realtime helper symbols. No route
inventory or deployment change. Rust oracle needs compatible
serde_json-a8f023c86f47a11a, uuid-13972e30c4b3aa0b,
http-5210ff9651d98baa, reqwest-3b6ae1840e873e87 rlibs.
Actual socket handshake, reconnect, timed events, auth and
backpressure remain next private synthetic listener stage.

## Stage 2: actual private synthetic WebSocket listener

Same VR_WITH_REALTIME_CONTRACT_TEST OFF-default adds noninstalled
vr_realtime_ws_fixture_test. Requires explicit fixture-only flag,
current private netns != parent, if_nameindex sole lo. Binds only
127.0.0.1:18300 inside disposable user/net ns. Original Rust oracle
on18301 compiled actual source ws/allowed_origin/send/serve/router,
valid_topic/parse_topics/decode_change/BUS from realtime.rs. Explicit
substitutions only: stub AppState with no DB, original cookie parser
and synthetic marker equality instead of real admin-cookie HMAC/
DB auth, fixture GET injection of synthetic Change/Gap instead of
PG LISTEN, one synthetic resource/queue/login row (no host sampling/
GPU/tasks/accounts). Rust original serve/timers/frames untouched.
No production route/auth/backend, no external requests.

C fixture LWS filter reads Host/Origin/Cookie raw lengths, rejects
known duplicate fragments and embedded NUL, uses prior strict origin
helper and synthetic cookie only; upgrade 101 then exact close code/
reason. Real WebSocket frames with fragment accumulation bounded8192,
binary discarded without buffering, UTF8 LWS validation, real close
1009 on oversized text, per-connection state and random v4 IDs.
Event-loop-only session list, outbound count16/aggregate256KiB,
monotonic five-second oldest queued timeout, close1013 on conservative
queue overflow, no worker or DB. Real monotonic 20s heartbeat, dirty
800ms flush, resources3s, queue20s and one static login row2s with
unchanged suppression/reset (not full original multi-platform
dedup). Fixture poll granularity100ms; compare event order where
specified (ack then resync, deletion then resync), not Tokio select's
nondeterministic independent snapshot order. Test-only health and
marker-gated synthetic notify/gap/burst GET endpoints, no real task
effect. JSON ready/queue/resource/login/entity envelopes use native
codec; generated event/connection IDs checked as v4 and timestamps
fresh RFC3339, normalized for comparison; task.deleted topic set
order normalized only.

Actual private paired Rust/C tests:
- 101 then origin4403 (missing/mismatch/port) before auth4401
  (missing/wrong synthetic cookie), exact reason, correct ready
  with query ignored; new connection new UUID on reconnect.
- Real protocol Ping/Pong and >8192 binary ignored, fragmented
  text subscribed/sorted then resync; invalid JSON/op/topic count,
  silent application pong with exact8192 followed by valid frame;
  oversized8193 close1009 exact reason. Synthetic notify/delete
  targeted immediate then dirty resync and Gap targeted resync.
- Resource/queue/login snapshot values exactly match synthetic
  original serve, remove+readd publishing resets login snapshot,
  unchanged login suppressed across actual2s poll. Both idle peers
  emit actual20s heartbeat within18.5..24.5s, app pong accepted.
- Conservative C-only burst32 notifications in one callback
  closes1013 (queue cap16), health still responsive. This is a
  bounded queue admission proof, NOT original send timeout5s
  parity or measured slow TCP reader/backpressure. No socket
  payload outside private namespace.
- Invalid UTF8 original EOF vs C explicit1007 fail-closed.
  Raw Cookie NUL or later duplicate NUL Rust HTTP400 vs C 101
  close4401/no ready; valid-first duplicate Origin/Cookie original
  ready vs conservative C close4403/4401. Exact raw cases asserted.
- **Verified cutover blocker:** /%77s/events and
  /bogus/../ws/events original404, LWS pre-callback normalization
  accepts handshake then missing-cookie4401. Tests intentionally
  unauthenticated and no event data; cannot expose live WS path
  before raw target admission. No claim all malformed headers
  rejected pre-upgrade or actual auth/session parity.

Normal repeats and ASan/UBSan/LSan fixture+codec (prebuilt vendor
libraries) pass, offline162 exact+9 strict rerun, full C build,
217-route audit unchanged and no realtime helper in videoroll-c.
Oracle additional Axum4ff9844633d3e2c1, Tokio d55a419280b0f24b,
Chrono dc82f54a0adbcaa5, futures_util0de83c1f830f0ac4, same
serde_json-a8f023c86f47a11a/uuid13972e30c4b3aa0b pair, Rust2024.
Still missing: real admin cookie/HMAC/DB verification, trusted
raw upgrade ingress path and header byte identity, PG LISTEN
commit/rollback and reconnection/gap/broadcast lag, actual queue/
resource/login DB/runtime DTO snapshots and caching, slow reader/
send timeout exactness, full connection lifetime and production
gateway/WS routes. Default /ws/events remains not_started.
