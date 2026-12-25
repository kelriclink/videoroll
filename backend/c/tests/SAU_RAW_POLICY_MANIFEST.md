# SAU raw-target policy candidate (offline only)

Review-only manifest and pure Python byte-vector fixture. These files are not
loaded by C, Caddy, Nginx or any deployment, and classification is not
authorization, route enablement or Rust HTTP parity. No transport, socket, DB,
network or production access is exercised.

Source: `rust/src/sau_account_native_v1.rs::router` declares public GET
health and protected accounts, account methods/check, social publish and
login-session methods under authentication. Axum also supports HEAD for GET.
`sau_check_native_v1.rs::import_account` extracts a platform String, while
`recheck` uses Path<Uuid>; `sau_login_native_v1.rs::start` uses a platform
String and get/cancel use Path<Uuid>. `sau_publish_native_v1.rs::publish`
uses a platform String. The shared Axum dynamic path therefore has different
argument grammar by method. This proposal admits only literal lowercase
platforms douyin/xiaohongshu/kuaishou and canonical lowercase hyphenated UUID
spelling; other Rust-valid spellings (including escaped kinds, case, or
compact UUID forms) are held, not claimed equivalent. No route count changes.

The fixture recognizes origin-form literal paths and splits the first literal
question mark once, retaining the raw query separately (including empty vs
absent). It denies unknown methods/paths, ambiguous duplicate policy matches,
control/whitespace, non-ASCII raw input, fragments, non-origin forms and
targets above a conservative 8192-byte test cap. The query is not interpreted,
decoded or used for admission; this is not a query parser or complete HTTP
framing policy. Read candidates are not grants; held and disabled mutations
are classified but never executed. GET/HEAD login session read remains a
candidate, not evidence of C implementation.

Existing C `src/http/server.c::vr_lws_callback` receives normalized URI
from LWS 4.3.5; `contract_path` strips API/auth/worker aliases. No normalized
request can establish original target identity. Existing private Caddy H1/H2C
orig_uri tests and exclusive C UDS binding prove distinct pieces, not the
composed boundary. Later separately reviewed work must qualify a first raw
gate before any proxy rewrite, per-role exclusive backend socket identity and
worker exclusion; no fallback or client-supplied URI trust. Actual auth and
framing, typed route grammar, headers, request/stream deadlines, uploads,
Range, disconnects, worker source identity, browser aliases, private HMAC and
desktop auth, TLS/H2/H3 and WebSocket must be qualified before deployment.
Existing SAU runtime and production ingress remain unchanged.

## Offline candidate evidence

Exact draft diff SHA256
`dd5cf23c2495961d6f3f242b9f22083257799cb39b03ce17e531c00a06b699a7`:
first wrapper exited 1 before Python because inherited sysfs exposes host
interfaces despite a distinct network namespace. No fixture result from
that invocation. A read-only inspection confirmed netlink's interface list
was only lo (down), no route, and namespace IDs differed from parent and PID1.
Corrected wrapper used netlink `ip -o link show` instead of sysfs and
`env -i PATH=/usr/bin:/bin python3 -B` with assertions enabled. Synchronous
success output: `PASS distinct namespace, lo only, no routes`,
`PASS offline SAU manifest shape/classification 98 byte vectors; no authorization`,
`PASS exact source fence and isolation`. Exact source diff pre/post matched;
no durable job ID was returned. These are pure manifest classification vectors,
not actual HTTP/transport, authorization or route parity evidence.
