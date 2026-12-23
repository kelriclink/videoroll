# Deployment-independent raw ingress candidate (design only)

Source reference: current main a2bf4afc, including
`tests/RAW_PATH_ROUTE_AUDIT.md` and its 217-row route classification.
The private Egress LWS fixture (3b13ceb5, e82bd9cc) proves two cutover
blockers with actual source-extracted Axum oracle: `/%66etch` and
`/bogus/../fetch` are original 404, but LWS normalizes before its HTTP
callback and sees /fetch; valid chunked original 200 but installed LWS
does not deliver body completion. The fixture has explicit 501 for
transfer-encoding and closes rejected/pipelined requests; no public
transport or default route. No change of service, package installation,
new parser or deployment is made by this design.

## Library boundaries observed

Installed Link headers / pkg-config: libwebsockets 4.3.5, libevent
2.1.13-stable, libcurl, libnghttp2, libnghttp3, libuv. No llhttp or
libmicrohttpd public header/pkg-config entry found. Versions below are
candidate APIs, not claims that a package is installed or a route works.

1. **Recommended evaluation: GNU libmicrohttpd for standalone HTTP/1
   services.** Official manual documents `MHD_OPTION_URI_LOG_CALLBACK`
   before URI parsing and its per-request context transferred to the
   access callback. Access handler's initial invocation is after headers
   without upload bytes; it can decline before body, then receives
   incremental uploads and final zero-byte callback. This is a better
   fit for egress/SAU standalone HTTP than a home-grown parser. It
   documents connection/memory limits and request completion callbacks.
   Risk: URI callback takes C string, not an explicit length; raw NUL,
   invalid controls, duplicate/obs-fold headers, query encoding and
   parser rejection before callback MUST be tested against selected
   modern version. Header enumeration, preferably length-aware APIs
   if available, must prove every duplicate observed. Inactivity
   timeout is not the original absolute body deadline. Suspend/resume
   does not itself implement deadline/cancellation (suspended connection
   may not time out in library). No package installed pending explicit
   dependency decision and code review.
2. **Installed libevent 2.1.13 evhttp is not sufficient by default.**
   Local header exposes request URI, input headers/body, max header/body
   sizes, generic callback and request-level header/chunk callbacks,
   but not server new-request callback `evhttp_set_newreqcb` (available
   in official 2.2.2 documentation). Generic server callback occurs
   after parsed request/body, so merely preserving URI or allowing
   chunked would not prove auth-before-body and exact deadline. A newer
   version's pre-request hook plus header callback is evaluable but
   still needs actual proof of raw target preservation, malformed NUL,
   headers and close behavior. Do not assume installed 2.1.13 API equals
   latest documentation.
3. **llhttp as fallback parser, not selected for live use.** Official
   library delivers explicit byte spans for URL/header field/value,
   headers-complete pause, body/chunk callbacks and completion; strict
   modes can remain enabled. It would solve observability better than
   decoded CString interfaces. However it is a parser, not a complete
   server: it requires building socket/event-loop, read-ahead,
   backpressure, timeouts, cancellation, HTTP response, TLS and upgrade
   lifetime. Do not develop a custom live HTTP parser or wire this into
   LWS RAW callbacks merely to recover raw bytes. If full server
   candidate fails, evaluate llhttp with offline byte-vector tests only
   before deciding transport architecture.
4. Existing Caddy raw-target guard evidence is useful for deployment
   defense in depth, but cannot prove unrestricted direct standalone
   listener safety. Never assume a reverse proxy covers internal service,
   worker or desktop direct paths; no new Caddy rule in this design.

Primary documentation:
- GNU libmicrohttpd manual, URI logging and limits:
  https://www.gnu.org/software/libmicrohttpd/manual/libmicrohttpd.pdf#page=17
- GNU libmicrohttpd access-handler timing:
  https://www.gnu.org/software/libmicrohttpd/manual/libmicrohttpd.pdf#page=25
- GNU libmicrohttpd request completion/inactivity:
  https://www.gnu.org/software/libmicrohttpd/manual/libmicrohttpd.pdf#page=16
- GNU libmicrohttpd connection/request lifetime:
  https://www.gnu.org/software/libmicrohttpd/manual/libmicrohttpd.pdf#page=54
- Libevent current public API: https://libevent.org/doc/http_8h.html
- Libevent built-in HTTP server: https://libevent.org/libevent-book/Ref10_http_server.html
- llhttp parser public API and strictness: https://llhttp.org/

## Proposed architecture and scope

Do not blindly replace all HTTP/WS callbacks. First evaluate a separate,
OFF-default, noninstallable H1 listener using library-provided raw-URI
and header/body lifecycle APIs. Private user/net namespace, loopback
only, fixed synthetic secret, no actual network beyond local fixtures.
Use the existing validation-only and pure contract helpers for
/health and /fetch only; valid /fetch remains 501. No route status
increase from this experiment. Do not run real DNS/egress, publisher,
worker or desktop actions.

A request envelope must keep raw target, method and validated header
occurrences separately from route arguments/body. Split raw query on
the first literal '?' exactly once. Match static segments literally;
never percent-decode an encoded static route or separator into a
different route. Use route registry per-parameter policies from the
audit, one decoding step only for typed dynamic params. Unknown normal
paths remain 404. Do not reconstruct a normalized target and forward
it as original. The browser/service proxy allowlist and downstream
authorization still apply; raw admission is not auth.

For H1, reject ambiguous framing before any service effect: exact Host
authority rules, no absolute-form/CONNECT/upgrade unless explicitly
supported, malformed request target (including NUL and encoded control),
duplicate CL, CL+TE, invalid or unsupported TE chain, duplicate HMAC,
invalid header bytes/obs-fold. Original strictly valid chunked
messages must be decoded by the library and counted as decoded body
bytes. Verify read-ahead/pipeline cannot dispatch a second request
after rejected first response; force connection close on rejection.
Use complete expected CL equality when present, separate body size
and header bounds; auth before body, absolute monotonic deadline from
header acceptance (egress10s), test slow trickle and missing final
chunk. Do not rely only on inactivity timeout. Auth/route checks on
original request identity before any worker start.

A per-request context owns raw metadata and body slots until admission.
Only a bounded worker retains independently owned validated data,
never a borrowed HTTP connection pointer. Notify-completed/disconnect
must cancel or detach result and release session state; only worker
completion releases actual active permit, owner drains before
library/pool shutdown. No event-loop blocking network/DB/filesystem.
Proof required for response lifetime, pause/resume and cancellation
before handing off any body to existing services. Validation-only
responses must contain static detail, never header or URL values.

For later integration prefer a typed service dispatch boundary, not
replaying raw HTTP to an LWS listener or trusting caller-supplied
raw-target header. The current LWS orchestrator has WS streams and
streaming upload/download; keep these separately gated. If selected
server only implements H1, H2/WS upgrade is explicitly unimplemented
in new listener; do not silently replace H2/WS surface. H2 equivalent
raw :path and framing/auth tests are required before enabling any new
H2 entrypoint. No production route can be marked implemented unless
original surface and acceptance evidence match.

## Acceptance matrix (future isolated library evaluation)

| Area | Required actual wire cases and failure invariant |
|---|---|
| Raw request target | exact literal /fetch and unknown404; /%66etch, /bogus/../fetch, repeated slash, encoded slash/backslash, double escapes, malformed percent, literal/encoded NUL/C0/DEL, encoded ?, query plus/duplicates, absolute-form, CONNECT/authority, fragment. Raw accepted string matches original wire bytes or parser refuses before any effect. |
| Route arguments | valid UUID canonical/simple/braced/URN according to original extractor; claim no static segment normalization; typed render-device special path/tail and once-decode, service catchall allowlist; compare original Axum request/status/DB effect on synthetic local data. |
| HMAC/auth ordering | missing401, empty/wrong403, valid OWS, embedded NUL/obs-text, duplicate later invalid and valid-first duplicate conservative403; no body worker or upstream on any rejection; original valid-first difference explicitly tracked. |
| H1 body | valid CL including exact32768 and +1, zero/missing, short/long/truncated, duplicate equal/conflicting, CL+TE, valid chunked segmented across reads, chunked exact and excess, malformed extension/chunk size/terminal/trailers; parser must not ignore extra bytes or dispatch a next request. |
| Timing | headers accepted before body, 10s absolute deadline despite periodic bytes, on completion just after deadline still408/no dispatch, auth rejection without waiting for incomplete body, Expect: 100-continue: no 100 before known authentication decision. |
| Pipeline/lifetime | rejected first plus valid second in one TCP write and segmented writes: one response with close, no second effect; healthy requests allowed according to documented keepalive policy; disconnect before/during/after worker, active shutdown, saturate body/worker limits while health stays responsive. |
| Trust | private fixture only, no DNS/real secrets; no direct alternate listener reachable or production config change; exact supported library version/build options, sanitizer and fuzz vectors then independent review. |

The immediate next decision is dependency approval and an OFF-default
library capability fixture, not deployment. Until a selected server
proves raw identity + decoded framing + auth timing in actual bytes,
retain default /fetch 501 and the broader LWS raw-path cutover blocker.

## Actual installed libevent capability probe (read-only)

`tests/raw_ingress_libevent_probe.py` compiles a tiny diagnostic
observer with installed pkg-config libevent 2.1.13-stable public
headers/APIs (no new dependency or CMake target). It requires explicit
fixture-only flag, differing parent/current net namespace and sole lo,
binds fixed 127.0.0.1:18200 only in disposable user/net namespace.
Generic callback reports raw URI and decoded synthetic body as hex,
header occurrence counts and synthetic-marker equality. It is **not**
an authentication implementation or route dispatcher, never calls
outbound transport. The same harness source-compiles exact original
Axum Egress router/auth/fetch in separate 18197 listener and its
synthetic local upstream on 18098 (original test-loopback cfg).
No public network or real secret.

Actual observed behavior:
- All eight raw request targets preserved exactly by
  evhttp_request_get_uri, including /%66etch, /bogus/../fetch,
  /fetch%3Fanything, //fetch, /fetch?x=1&x=2, /fetch%2f,
/fetch%00 and /fetch. Original statuses measured 404 for encoded/
  alias paths and 422 for literal /fetch with synthetic invalid body.
  This solves the raw URI observability gap of LWS for these inputs.
- Valid split chunked body decoded exactly in evhttp input buffer.
  Original paired local fetch returned200 and one upstream visit;
  observer returned only bytes/count/URI, no upstream visit.
- Unauthorized incomplete Content-Length100 at both listeners:
  original immediately401, observer no response during additional
  .3s after original; after remaining99 bytes delivered generic
  observer callback returns401 with body_bytes100. Installed
  generic callback cannot enforce original auth-before-body.
- Unauthorized Expect:100-continue: original directly401; installed
  libevent sends 100 Continue before generic handler, then sees100
  body bytes and returns401. This is a stronger timing blocker.
- Raw request-target embedded NUL rejected400. **Header NUL
  suffix is discarded before callback**: synthetic-marker followed
  by NUL+tail is exposed as exact marker, first_auth_len16, count1,
  probe reports equality true. Original actual raw token+NUL+tail
  rejects. Therefore installed C-string header boundary is not
  safe for HMAC validation even if auth timing were improved.
  Duplicate auth and CL are visible as two occurrences but not
  automatically rejected; this alone is insufficient.
- Normal and ASan/UBSan/LSan observer code runs pass (system libevent
  prebuilt); mismatching namespace refuses. The documented blockers
  are explicit assertions, not silent expected-success or approval.

**Decision:** do not replace default LWS ingress with installed
libevent 2.1.13. Raw URI/chunked capabilities are useful but
header-byte identity and auth timing fail. A newer libevent
pre-header/server-hook evaluation would still need the raw NUL
proof; recommend first evaluate supported MHD URI and length-aware
header APIs after dependency approval, or offline llhttp byte-span
parser capability if needed. No production route, dependency or
server changes, no package installation.
