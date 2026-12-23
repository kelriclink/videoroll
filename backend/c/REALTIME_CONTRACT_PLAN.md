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
  clear-login boolean computed from original subscription transition;
  actual login snapshot dedup/SQL and periodic timing not implemented
  by codec. Resource envelope previously independently verified in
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
