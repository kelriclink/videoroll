# Egress fetch migration: dormant policy and remaining transport gate

## Status

The standalone C Egress health role is implemented. **POST /fetch remains not_started and returns 501 after HMAC.** This batch adds a pure policy library linked only into `vr_egress_policy_test`, not `videoroll-c`, HTTP server or service library. It has no real resolver, socket, HTTP transfer, database, redirect processing or SSRF bypass/test exception. A callback-only offline resolver-stage lifecycle harness is also linked exclusively to a test executable. A parsed URL is a *candidate*, never proof that an outbound connection is safe. No production deployment or external network test is authorized.

## Original behavioral sources read

- `rust/src/bin/videoroll-egress.rs`: dedicated DB-independent process, exact container-bind opt-in and secret startup. No admin/API routes.
- `rust/src/egress_gateway_v1.rs`: `EgressState::{from_secret,check}`, `FetchRequest`, defaults, `FetchResponse`, `fetch_http`, `fetch`, `target`, `public_ip`, `isolated_loopback`, `endpoint`, `request_headers`, `content_type_ok`, `response_headers`, `redirect_status`, `research_page_allowed`, `research_page_text`, existing tests.
- `rust/src/agent_tools.rs::page_text`: only existing search result, bounded retrieval budget and lease; revalidates cached evidence against endpoint policy. This internal research path is a separate feature from the generic service and must never gain arbitrary caller-supplied destinations, headers or redirects.
- `rust/tests/egress_gateway_prod_guard.py`, `egress_gateway_v1_isolated.py`, `native_deployment_isolated.py`. No direct frontend caller found; the health role is internal.
- C local authoritative API declarations: `<curl/urlapi.h>` CURLU parts/flags, `<arpa/inet.h>` inet_pton, `<sys/socket.h>` / sockaddr types. Avoid hand-parsing a host and then dialing a second differently normalized URL.

## Original contract and staged C boundary

| Stage | Original Rust | Dormant C / required future work |
|---|---|---|
| Authentication | Missing internal token 401; present mismatch 403 before input body | Already in health role, stronger C existing >=16-byte nondefault secret. No fetch activation. |
| Request body | 10s total read deadline, 32768 bytes maximum, malformed JSON 422 | Offline parser enforces 32768-byte size and known-field types, repeated fields, limits. HTTP body deadline not yet implemented for fetch. |
| Request defaults | timeout 20s, max_bytes 500000, redirects 5, headers empty | Same defaults. Valid limits 0.1..60s / 1..2000000 bytes / 0..5 redirects. JSON object-only intentionally stricter than possible Serde sequence representation. |
| URL | Parse absolute HTTP(S); 4096-byte max; default port 80/443; no userinfo/password/fragment; no zone "%" hostname | CURLU validates same core plus strict unambiguous ASCII lexical candidate, rejects raw controls/space/backslash, percent in authority, ambiguous numeric literals, empty userinfo, single-label DNS names, no non-default/alternative port, no Unicode URL/IDNA normalization. This is a deliberate fail-closed compatibility restriction. |
| Headers | Default Accept + User-Agent; lexicographic BTreeMap first 16; remove credentials/framing/forwarded/internal tokens; trim and cap at 1024 Unicode chars, reject invalid name/value | Dormant stricter allowlist Accept, Accept-Language, User-Agent only. Drop other headers, refuse >16 raw map members, reject controls/duplicate allowed normalized keys, cap 1024 bytes. No outgoing serialized HTTP headers. Do not treat this as original arbitrary header compatibility. |
| IP literals | Deny conservative reserved IPv4 ranges; IPv6 only 2000::/3 with exceptions, mapped IPv4 recurses; original feature-gated isolated loopback fixture only | Binary inet_pton + prefix tables; no lookup, no socket; all original denied examples, deliberately also deny 2001::/23 protocol space and 3fff::/20 documentation range. Production policy has **no** test-loopback exception. Recheck current IANA special-purpose registry before any activation. |
| Resolved answers | Resolver max16 actual blocking DNS tasks; dedupe preserve preference; any private/non-global answer rejects entire target | Pure function takes externally supplied bounded address list (max64); refuses empty, wrong family/port/scope, any private/mixed, mismatch with a literal, mutated candidate. The dormant resolver-stage helper gives an injected fixture callback up to 16 blocking slots, retains each until its callback returns, uses the caller's absolute monotonic deadline, refuses overload, and preserves independent worker/caller lifetimes. No real resolver or connectivity. A hostname is never implicitly global. The literal shortcut is pure and uses no DNS slot; not a dial permit. |
| Dial | One verified IP pinned per hop; no proxy; original hostname/SNI/TLS; fresh reqwest client; remote peer matches selected IP | **BLOCKER:** no network transport in this batch. Implement and independently verify correct pinning before enabling fetch. |
| Redirect | Only 301/302/303/307/308; resolve Location relative to original URL; validate target/DNS/peer every hop; max hops; missing valid Location returns upstream status with empty body | Not implemented. No automatic redirect/retry. |
| Response | Text/*, JSON/+json, XML/+xml only; cap bytes while streaming; base64, upstream status, repeated Latin-1 headers and truncated flag; overall 0.1..60s deadline including fetch semaphore, DNS and redirects | Not implemented. No response accepted by dormant policy. |

## Transport acceptance gate (future review, not implementation)

1. Re-review any route activation separately. No general URL forwarding through admin service or startup deployment. Read full original Rust + actual C libcurl/libwebsockets versions before code.
2. The offline resolver lifecycle helper covers retaining the permit until its injected callback exits, even on request disconnect/deadline. Production still needs a tightly controlled getaddrinfo wrapper and independently verified fetch admission queue/deadline integration. Unlike Rust's queued semaphore wait, this staged helper returns BUSY on saturation; the future bounded wait policy must be an explicit decision. Use numeric literal directly; host lookups use absolute DNS name to avoid search-domain surprises, while preserving original host for URL/SNI and TLS. Validate every returned sockaddr, scheme default port, family, scope and literal equivalence, and reject mixed/non-global/empty/excess lists. Do not trust a DNS name suffix alone.
3. Use fresh dedicated libcurl easy handle per hop, `CURLOPT_RESOLVE` for exact validated address, fixed URL, protocol restriction to HTTP/HTTPS, disabled proxy/ambient proxy, disabled redirects, no user-supplied Host/connection/proxy/security headers. Do not use alternate resolver, connect-to, Alt-Svc/HSTS reinterpretation, reused connection or user-controlled socket settings. Keep certificate and hostname verification. Require socket-open boundary and `CURLINFO_PRIMARY_IP`/port checks to agree with the verified peer; a post-connect check alone is insufficient. Exact behavior for IPv6/mapped addresses, TLS SNI and failure path must be integration tested.
4. Parse each redirect Location into a new candidate and repeat all URL/IP/resolve/pin checks. Preserve total request deadline across queue, DNS, redirects and streaming; do not reset timeout on hop; no application retry on ambiguous outcomes. Check cancellation before DNS, before socket and while receiving.
5. Limit response headers and body prior to effects. Preserve explicit content type and bounded/truncated bytes, upstream status, original URL/base64 and repeated Latin-1 response header semantics. Review decompression and header size abuse before enabling. HTML parsing/research is separate and requires original evidence/lease budget.
6. Safe acceptance environment: test-only executable in private network namespace, no real external routes; local synthetic DNS/address resolver and controlled fixture servers only. Build production binary without test exception. Verify no socket-open event for blocked/mixed/rebind/redirect/private/metadata/alternate numeric/IPv6 transition targets, no proxy bypass, no downgrade/race, no Host/auth/token/cookie leak, and real bounded cancel/timeout/truncation behavior. Pinning and TLS/SNI need fixture instrumentation, not assumptions based on URL parser success. Do not issue even a single actual public fetch until explicit production readiness decision.

## Evidence in this batch

`vr_egress_policy_test` contains original unit policy examples and added deny boundary/alias/encoded authority, mixed address order, wrong port/literal/mutated candidate, strict JSON/header and numeric limits. It runs in a fresh network namespace and statically has no socket/getaddrinfo/connect/curl_easy dependencies. A separate GCC AddressSanitizer + UndefinedBehaviorSanitizer build with leak checks passed in another isolated network namespace. No true fetch request executed; not a Rust/C transport differential or route acceptance. Original embedded Rust pure vectors were used as behavioral source, not a claim that every stricter edge matches. The 217 inventory and status stay unchanged until transport is actually safe and verified.


## Offline resolver-stage lifetime proof

`egress_resolver_stage.c` is linked only into the dormant test policy library. The API copies a validated canonical target and a caller-supplied absolute monotonic deadline (at most 60 seconds), admits at most 16 actual blocking fixture callbacks, and returns a nonblocking poll handle. The caller and detached worker each own a reference. Timeout, disconnect or pool stop mark results invalid without freeing the worker or recycling its slot; worker-owned state is released before decrementing active count. Shutdown refuses new jobs, cancels active results, and waits only to the owner's deadline; a drain timeout prohibits pool/callback-argument destruction rather than freeing live state. Caller handles may outlive the drained pool safely. A validated literal is returned offline with no callback.

`vr_egress_resolver_stage_test` deterministic gates exercise two blocked callbacks, caller cancel/release, deadline expiry, third admission refusal until a real callback returns, resolver preference, literal shortcut, mixed/private/wrong-port/empty/excess/failure and tampered target rejection, stop/drain/destroy and caller handle after pool destruction. It additionally fills all 16 slots, refuses the 17th and proves shutdown keeps all 16 reserved until unblock. The tests pass in a private network namespace, five repeated lifecycle runs, and separate GCC ASan/UBSan/leak checks of policy/resolver/test source (existing yyjson library dependency). nm confirms no socket/getaddrinfo/connect/curl_easy in dormant library and no policy/resolver symbols in server.

This does **not** test actual libc DNS cancellation, address gathering, real pinning or curl transport. Callback storage and pool destruction are owned by a single lifecycle coordinator; the future worker must hold its actual DNS permit through an uninterruptible libc resolver even if the HTTP thread expires. If that resolver cannot drain, a controlled process-level shutdown policy is needed; do not promise in-process forced interruption. No test-loopback escape is added to production policy. No route state change.

## Offline original typed fetch/header contract (separate OFF-default target)

The original standalone path calls EgressState::check before reading the
32768-byte body with 10-second deadline, then serde FetchRequest, URL
length, total timeout/fetch limit, request_headers, target and endpoint
per redirect. Source checked against egress_gateway_v1_isolated.py and
EGRESS_GATEWAY_NATIVE_V1.md. This batch adds only the typed and header
stage in `VR_WITH_EGRESS_FETCH_CONTRACT_TEST=ON` (default OFF). The
noninstallable executable has no live ingress, resolver, socket or
transport functions; it never links into videoroll-c. Original strict
egress_policy and resolver stage remain unchanged.

`vr_egress_fetch_parse` bounds input at 32768 bytes, uses vendored
yyjson raw numeric lexemes to preserve unsigned serde types (including
negative zero rejection), exact known-field duplicate/type/default
semantics, struct sequence semantics, byte-counted URL (not target
authorization), original max_bytes/timeout/redirect limit ordering.
Unicode trim is ICU, ASCII header-name fold/token checks, original
BTreeMap sorted exact key duplicate-last before first16, Unicode scalar
value limit1024, forbidden-header skip priority and normalized
last-write. Original projection may include arbitrary custom headers:
it is explicitly offline comparison-only and must never be passed to
transport. Unknown input URL/headers are synthetic, no credentials.

Separate conservative output projection uses only accept, user-agent
and accept-language, max1024 UTF-8 bytes, strips all other fields and
every name nominated (case insensitive, comma-separated) by *any*
raw Connection value, including overwritten duplicate or out-of-first16
values. This intentionally differs from original which ignores only
literal forbidden header names, not Connection nominations. It does
not replace full strict request/target admission, DNS/IP validation,
pinning, deadlines or redirect checks.

`egress_fetch_contract_differential.py` compiles exact original
FetchRequest, request_headers, URL and limit check excerpts with
installed Rust serde/http/serde_json and executes 79 exact input
vectors in isolated net namespace, plus four conservative header
guards. Test inputs include duplicate known fields, BTreeMap order,
unicode values/truncation, invalid CRLF/NUL/control, ignored invalid
forbidden values, >16 headers, scalar vs byte sizes, unsigned -0,
overflow and request size. No handler/route inventory increase.
Future response data and HTTP adapter stages require independent
review before any dial, remain test-only and default OFF.

### Offline response contract, no dial

The second OFF-default executable projects synthetic response fields
through original content_type_ok, response_headers, redirect_status and
fetch's chunk truncation/FetchResponse. Response header names/values are
explicit length byte spans validated as HTTP tokens/field bytes. Bounds
256 header fields and 128KiB raw aggregate deliberately tighten the
original unrestricted map (502), so merge storage and Latin-1 UTF-8
projection are bounded. First Content-Type/Location wins, MIME accepts
the original text/, JSON/+json, XML/+xml rules; HeaderValue::to_str
rejects obs-text anywhere in MIME/Location. Repeated fields keep their
original order and join ", "; response fields are JSON data, never
forwarded as HTTP response headers. Original preserves all upstream
response fields including headers that would be forbidden outbound.

A redirect with no usable Location returns original status/headers and
empty untruncated body even for invalid MIME. With a Location and
remaining hop budget, offline result is a distinct status=0 raw
proposal (not a successful FetchResponse and not a joined or validated
destination); exhausted budget 403. Future adapter must resolve/join
then revalidate destination and maintain total deadline and no implicit
redirect. Nonredirect allowed MIME body append is capped 1..2,000,000,
exact-limit body is not truncated until subsequent nonempty bytes.
OpenSSL EVP_EncodeBlock produces original standard base64; test-only
body memory bounded, no streaming wire read.

`egress_fetch_response_differential.py` runs actual source-extracted
Rust functions and response loop with injected HeaderMap/chunks,
110 exact vectors including repeated Latin-1, binary rejection,
Location obs-text/missing/empty/duplicates, 301/302/303/307/308 vs other
status, upstream 429, exact and overflow 2MB, zero chunks and multiple
chunk boundaries. Two additional C-only conservative field count/size
guards. ASan/UBSan/LSan for adapter/harness (vendor yyjson prebuilt)
passed. Existing 79 request vectors and 4 conservative outbound
guards rerun, build passes. No direct socket/connect/getaddrinfo/curl
references; no production binary symbols. No actual upstream response,
transport timing, URL join, pinning, TLS or HTTP parser acceptance
claimed. Both test targets remain OFF by default.

### Private numeric loopback fixture HTTP adapter (never live ingress)

The third OFF-default, noninstallable executable lives entirely in
tests/egress_fetch_loopback.c, separate from production server and
the dormant address policy. Runs only with explicit fixture-only
flag, parent and private net namespace IDs matching a real
/proc/self/ns/net read with different parent, plus if_nameindex
reports exclusively lo. The Python harness creates a new user/net
namespace with lo only, brings up private lo, binds its own synthetic
127.0.0.1:18098. No actual public network or DNS. C only accepts exact
literal "http://127.0.0.1:18098" and an enumerated fixture path. No
general URL, port, host, DNS answer, user-controlled socket, TLS or
arbitrary redirect path can reach curl. Test-only fixture redirect
supports only an enumerated absolute-path or the exact same literal
host/path; anything else is refused conservatively, not claimed
as exact production target/error parser.

Installed libcurl header APIs used directly: fresh easy handle each
hop, CURLOPT_RESOLVE numeric literal, IPv4, interface lo, HTTP only,
no auto redirect/proxy/netrc/HTTP auth, ambient dummy proxy ignored,
one socket-open callback permits exactly AF_INET/SOCK_STREAM/TCP,
127.0.0.1:18098, no other socket. Verify CURLINFO_PRIMARY_IP,
PRIMARY_PORT and final status before releasing response. Dedicated
monotonic deadline across all hops, timeout remaining on each,
no retry. Raw header count/aggregate bounded, status/header separation,
ignore trailers, body chunk cap. Stop intentionally at end of
redirect or denied MIME headers (do not wait for their payload) and
on first over-limit body chunk; accept only those specific callback
aborts with valid peer/status, otherwise 502. Outbound header
projection uses conservative allowlist and nominated removals, not
the arbitrary original diagnostic projection. This does not replace
the existing strict policy's request/destination admission.

Actual full original Rust fetch, target, endpoint and request
headers source compiled using installed reqwest/tokio/ipnet with its
own original egress-test-loopback cfg guards. Rust oracle uses only
fixed synthetic inputs and the same isolated private net namespace.
17 exact Rust/C paired HTTP response results and upstream path
visit sequences: textual/JSON echo (no auth/cookies/internal token),
exact/truncated body, 429 repeated Latin-1, image deny, redirects
including absolute/path/missing/limit/loop/nonlocal, slow redirect
and trickle total deadline, slow forbidden/redirect payload not
read, request limits. Six C-only invalid targets and mismatching
namespace refusal without fixture visits; no /private visit.
Normal repeat and ASan/UBSan/LSan of fixture and helper sources
(prebuilt vendor yyjson/curl/OpenSSL) pass. Full build still has
no test symbols in videoroll-c. Actual production route remains
not_started/501.

Not a production-ready transport: no trusted DNS callback to pinned
real IP, arbitrary URL parser/join/policy integration, TLS SNI/cert,
IPv6, HTTP2/compression protocol parity, socket/rebind malicious
network tests, production HTTP auth/body queue/deadline/cancel,
connection lifetime or provider rollout. Fixture-level timeout only;
there is no live ingress/disconnect to cancel. Any such next stage
requires independent design review, no external dialing or route
activation from this candidate.

### Private TLS/SNI pin fixture (separate mode, never live TLS route)

Original reqwest builder preserves URL host for TLS/SNI and uses
resolve(host, SocketAddr(ip, port)), no proxy, no redirects, per-hop
client and outer total timeout. Original test-only loopback exception
allows only literal 127.0.0.1:18098, which cannot establish named
hostname/SNI behavior at default HTTPS port safely without a fixture
injection. The TLS oracle therefore retains the exact original
target/fetch/request_headers/response/client code and explicitly
replaces only endpoint with a fixed map of two synthetic names to
127.0.0.1:443, plus adds temporary synthetic CA to the original
reqwest client builder. No claim unmodified production DNS/IP or
trust-store parity. Scheme downgrade is deliberately denied by the
fixture map, while original production permits an HTTP default-port
target subject to its normal address policy.

Existing OFF-default test-only loopback binary adds explicit
--tls-fixture-only mode. Real private net namespace check and sole
lo required before even reading CA. Only https://synthetic.invalid
and https://wrong.synthetic.invalid at default 443, enumerated fixed
paths, numeric CURLOPT_RESOLVE and lo; socket-open permits exact
AF_INET TCP 127.0.0.1:443, one per hop. Preserve URL host/SNI,
CURLOPT_SSL_VERIFYHOST=2, SSL_VERIFYPEER=1, CAINFO_BLOB with explicitly
read temporary synthetic CA, session cache disabled. CA root must be
a single /tmp/vr-egress-tls-* directory opened nofollow, regular
nofollow marker and exact ca.pem/other-ca.pem file, cap64KiB; no
arbitrary filesystem or ambient CA path read by fixture code.
Fresh handle each hop, no proxy/auth/netrc/auto redirects; exact
peer IP/port/status check. Only same fixed hostname paths or
the alternate synthetic hostname are followed; the latter fails
certificate hostname validation. Wrong port/scheme/unlisted host
refused before socket. No arbitrary DNS/URL join/transport.

`egress_fetch_tls_differential.py` creates two disposable CA keys/certs
and one server cert with SAN synthetic.invalid in private temp dir,
launches a private user/net namespace HTTPS mock at 127.0.0.1:443.
No external connections, actual host config changes or credentials.
13 exact actual original Rust client/C result pairs and exact SNI,
HTTP Host and upstream request sequences: valid cert/pin, header
echo with Host/cookie/auth/internal-token stripped, 429 Latin1,
truncation, relative and absolute same-name redirects, wrong-name
redirect and direct wrong-name cert fail 502 with handshake but no
HTTP request, wrong synthetic CA fails likewise, wrong port/scheme/
unlisted name and exhausted hops deny without second handshake.
Ambient dummy proxies and wrong CA env deliberately set.
Eight extra C-only invalid targets plus missing marker/symlink CA/
wrong namespace reject without any TLS handshake. Normal repeated
and ASan/UBSan/LSan helper/harness runs pass (prebuilt vendor
libraries), prior 17 actual HTTP fixture regression also passes.
Full C build, no production route/symbol changes.

Remaining public transport gates: trusted DNS callback and fully
verified address lists, arbitrary safe URL join and per-hop target
revalidation, actual TLS store/SNI/IPv6/HTTP2/compression protocol
parity, deadline/cancel integration with HTTP body admission and
resolver lifetime. No activation and no public dialing here.

### Standalone private HTTP ingress fixture (not production /fetch)

The fourth OFF-default, noninstalled test target
`vr_egress_fetch_ingress_test` compiles the test-only fixed numeric
HTTP adapter as a helper with no standalone main. It refuses default,
live or missing fixture flags and mismatched private net namespace
before curl/listener creation. Only fixed 127.0.0.1:18198 in a new
user/net namespace whose sole interface is lo; synthetic upstream
remains exactly 127.0.0.1:18098. No DB/config/real secret read.
OpenSSL HMAC derives the original token of one hardcoded synthetic
test secret and exact context; custom header length/copy, embedded
NUL rejection, ASCII OWS trim, constant-time compare with exact
67 bytes. Auth precedes all body/admission work, absent401,
invalid/empty403. Body bounded 32768 bytes, no incoming MIME
requirement (original fetch_http uses Request<Body>), empty422,
oversized413, actual absolute body deadline timer10s ->408.
Eight body slots and four real asynchronous worker slots intentionally
tighten original concurrency; excess synthetic503. No blocking curl
in lws_service; detached worker owns body/result ref and cancel flag,
session disconnect drops ref and signals cancel, worker uses progress
and pre-dial checks; event-loop timer polls retained job, no worker
wsi pointer. Process drains workers before curl global cleanup, exits
failure rather than cleaning up live worker. Fixed synthetic mock
response wrapper is converted to original Axum HTTP JSON result,
original methods and HEAD/health status, errors remain detail-only.

Actual original full Rust egress_gateway_v1 router, EgressState,
fetch_http, target/endpoint/fetch compiled with existing Axum,
reqwest and original egress-test-loopback guards, using the exact
test-only secret. Both listeners and synthetic upstream run in same
private namespace and use no real outside network. 25 paired exact
HTTP status/body and upstream visits: methods/health/auth, whitespace/
empty/missing/wrong auth, arbitrary incoming MIME, binary upstream
denial, headers stripping, truncation/redirect, malformed JSON,
duplicate field, invalid limit/header, exact 32768/32769 byte size
and auth-before-oversize. Raw embedded NUL/obs-text/invalid-first
duplicate never auth or dial; original valid-first duplicate behavior
exact. Both actual 10-second incomplete body deadlines return 408
with matching detail and no upstream visit. C-specific eight body
slot release and four active worker limit, responsive health,
disconnect and active shutdown/drain passed. Default/live/bad
namespace flags refuse. ASan/UBSan/LSan fixture/helper (prebuilt
vendor deps) passed; prior 17 HTTP and 13 TLS paired regressions
passed after helper/cancellation refactor; full C build and no
production linkage.

**Verified cutover blockers, not hidden by fixture tests:**
- Original valid chunked transfer-encoding POST returns 200; LWS
  installed body callback never delivers completion, initially
  timed out 408. This fixture now explicitly fails closed 501
  for any transfer-encoding, no transport. A trustworthy raw
  body/framing admission layer is required before live parity.
- Original /%66etch and /bogus/../fetch return 404. Installed LWS
  normalizes before callback to /fetch, fixture intentionally invalid
  request body returns 422. /fetch%3Fanything remains404 in both.
  Probes used invalid body and made no upstream calls. Raw path
  normalization remains cutover blocker; do not expose live route.

Ingress Rust oracle requires Axum's matching serde variants, not
the pure helper oracle pair: serde_json-a8f023c86f47a11a.rlib and
serde-392d47d40ace0db0.rlib (same release dependency directory).
Additional axum-4ff9844633d3e2c1, hmac-1760ab5e7983a0aa,
sha2-0a286022baa81d2d, subtle-c1eb0cc7fda245af,
hex-4dc0c9f3bcb01a01 rlibs. Earlier pure/transport oracles keep
their verified compatible serde pair. No route inventory increase,
default production /fetch remains 501. General DNS/pin/TLS transport,
raw ingress and full original concurrency/lifecycle still gated.

### Private ingress hardening before any default validation route

Reviewer-required H1 safety proved on the private fixture only:
custom_name_foreach counts every occurrence of the exact HMAC name;
any duplicate is rejected403 even if first is valid. This deliberately
tightens Axum's first-value behavior (original valid-first200,
fixture403). Actual raw later invalid NUL/obs-text, empty and even
second valid token never dispatch. Exact copied length/embedded NUL
check still used for sole value. Content-Length duplicate fragment
detection (copy + fragment length), explicit transfer-encoding
refusal, expected received length equality at body completion and
before append, monotonic deadline stored from initial authenticated
body admission and checked again before append/completion. All
/fetch replies and other header-only rejected routes advertise
Connection: close; no second dispatch. Four raw H1 pipeline probes
(first bad HMAC, invalid JSON, wrong method, missing path then valid
authenticated /fetch) each receive exactly one response, close and no
upstream visit. Same/conflicting duplicate CL and CL+TE probes
fail closed without any visit. Normal 25 original paired cases,
10s timer, body/worker caps, active drain rerun; ASan/UBSan/LSan
fixture/helpers pass. Raw URI normalization and unsupported chunked
body remain explicit cutover blockers; shared server is unchanged.

### Offline validation-only decision (not default route)

`vr_egress_fetch_validate_only` composes the reviewed exact typed
request/limits/header parser and existing conservative CURLU target/
literal public-IP policy. Returns only a static error or explicit
501 "C egress fetch is not migrated yet" for syntactic candidate.
Never returns normalized target, header data, or network capability,
does not call resolver/address list, curl easy, socket, HTTP or DNS.
OFF-default noninstalled test target only; production `server.c`
unchanged. This helper assumes a bounded complete body already
admitted by future trusted ingress; no real credentials are inspected
or stored by the test. Before any real use, review parser allocation
zeroization and raw body/framing trust.

Actual original typed/headers and target/public_ip source excerpts,
numeric literal parsing only (not endpoint/to_socket_addrs): 51 exact
validation outcomes for malformed/duplicate/type/limit/size/header
body, HTTP/HTTPS/default ports, non-global IPv4/v6/mapped/transition
and public literal or synthetic hostname. Eight explicit conservative
differences with exact asserted statuses/details: localhost/ambiguous
numeric aliases, leading-zero port, Unicode/space/escaped authority,
additional IPv6 documentation range. Source oracle injects only
the explicit 501 after syntactic parse/IP check because original
would otherwise proceed to DNS/transport (not exercised).
No successful fetch, no public DNS or dial. ASan/UBSan/LSan pass;
exact undefined API check shows no socket/connect/getaddrinfo/
curl_easy dependency, production binary no helper symbol. Full C
build and 217-route audit unchanged. Default route remains 501 until
raw ingress/frame, actual DNS/pin and transport acceptance.
