# Private /fetch refusal/admission source (not transport)

Rust oracle: standalone rust/src/bin/videoroll-egress.rs,
egress_gateway_v1::{EgressState::from_secret,check,router,fetch_http,fetch,
request_headers,target,endpoint}. The original route is DB-free and accepts
internal HMAC then bounded typed JSON, limits/header policy, target and all-public
DNS, pinned GET per-hop, peer check, redirect, MIME and actual response bytes.
B105/B126/B132 still lack trusted standalone resolver execution and an owned
listener-to-worker lifecycle. No generic network path is activated.

New opt-in (existing OFF VR_WITH_EGRESS_FETCH_CONTRACT_TEST), noninstalled
EXCLUDE_FROM_ALL executable vr_egress_fetch_private_h1 receives a single
inherited unnamed stream AF_UNIX socketpair with parent PID/UID/GID checked.
No bind/listen/accept/connect/DNS/files/DB, no generic service integration.
Literal POST /fetch (literal query separate), bounded CRLF request headers,
one raw internal service token with existing C HMAC config, auth before any
body read/allocation, fixed exact length <=32768 and absolute 10-second body
deadline. Ambiguous framing, Expect/TE, duplicate token, noncanonical path,
non-H1.1 and invalid header syntax are held/refused, not claimed Rust parity.
Authenticated fixed body uses existing full typed parse and pure policy:
known malformed JSON/URL length/limits/header and destination refusals produce
the real static Rust-style JSON errors; valid destinations remain explicit
501, no fake FetchResponse. Socket closes after one response, no pipeline.
No production listener changes and no B126/B132 gate activation.
C's stricter secret/target parsing and raw frame subset remain differences.
Contract status inventory_only; route partial source, zero new executed tests.

Future private socketpair fixture verifies exact binary SHA, child exe/argv
session/group, pidfd teardown and bounded response; checks auth-before-body,
raw route, malformed payload, destination denials, fixed length timeout,
framing holds and valid 501. No build or fixture execution in this wave.
Actual resolver ownership, timed reap and permits, DNS all-answer/pin,
libcurl TLS/peer/redirect/response transport, real isolated Rust/C HTTP
differential and production listener activation remain separate work.
