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

## Offline dependency recheck and repository binding boundary (2ecad517)

Local read-only checks: neither libmicrohttpd-dev nor libmicrohttpd12t64
installed; no microhttpd.h in installed include paths, no pkg-config
entry, no matching cached apt archive. Existing Debian trixie apt
metadata offers both version 1.0.1-4, but metadata is not an offline
dependency. No network/apt install/download authorized, so MHD
capability experiment is blocked.

Caddy also not installed or cached locally. Prior independent Caddy
2.11.2 (trixie-backports) package was extracted into a disposable
directory and removed after test. Its recorded package hash
e11c13b0e0e62ec7b28a04add94b9af276c27fa8e7ee6c0da6165fb7cb8c3989
is historical evidence, not a currently available binary. Do not
download/install without separate approval. A narrow future encoded
slash exception is only a proposal: exact PATCH literal
/api/v1/render-management/workers/<canonical UUID>/devices/ prefix,
then the previously synthetic advertised Linux-shaped tail
linux:/dev/dri/renderD128 (literal colon/slashes or exact %3A/%2F
spellings, either hex case; for broader numeric suffix, test actual
advertised matching first). No encoded static prefixes, arbitrary
slash, dot/empty segment, double-escaped separator, backslash/control,
or query-derived route data. Existing general/device/artifact gate
unchanged. Require actual Caddy H1/H2, synthetic PostgreSQL exact
original Rust/C label update, unadvertised ID, native/V1 gate, auth,
wrong method and unchanged snapshot on rejected variants. Cannot
claim without binary and actual test. Known literal tail fixture is
not proof of deployed Linux device IDs.

### Repository deployment boundary (tracked templates only)

No production service configuration or runtime secrets inspected.
deploy/rust-native/run-role.sh fixes TCP loopback on 18080 (API),
18082 (Bili), 18083 (subtitle), 18084 (YouTube), 18086 (egress),
18087 (SAU); web via Nginx on loopback13001. systemd/videoroll-rust@
and Web service use same videoroll user/group; no PrivateNetwork,
JoinsNamespaceOf, IPAddressDeny/Allow or socket ACL separating
callers. C config/LWS context use TCP host/port. Egress/SAU default
loopback unless explicit container-bind opt-in, but loopback is not
an exclusive trusted gate. Host-local processes/host-network
containers can still reach loopback. Env example trusts loopback
proxy CIDRs, not unique ingress identity. Template is not proof of
actual deployed runtime state.

Nginx template passes matching /api/v1 and render-workers/v1 with
no replacement URI, but /api/ and /api/ws/ aliases use proxy_pass
with replacement URI; /playout/ rewrite and internal desktop grant
subrequest construct paths. Nginx official docs state location
matching uses normalized URI and proxy_pass with URI replaces
matching normalized part. Upstream raw gate after transformations
cannot recover wire target identity. Any Nginx-based raw gate must
use original $request_uri before normalized location/rewrites,
scoped for every API/worker alias while retaining separate desktop
auth, ffplayout and static paths. Existing Caddy orig_uri proof
must occur at first proxy hop, not downstream of URI-changing
proxy; no config change. References:
https://nginx.org/en/docs/http/ngx_http_core_module.html
https://nginx.org/en/docs/http/ngx_http_proxy_module.html
Caddy Unix upstream and method/URI behavior:
https://caddyserver.com/docs/caddyfile/directives/reverse_proxy

### Actual installed LWS filesystem Unix socket boundary capability

tests/raw_ingress_uds_probe.py compiles separate read-only fixture
with installed LWS public API, no project dependency or production
server. In disposable net namespace sole lo, invokes documented
LWS_SERVER_OPTION_UNIX_SOCK with filesystem iface and
unix_socket_perms owner:group. Installed header states mode0660.
Root fixture temp dir mode0711, socket actual0660 daemon:nogroup;
no TCP listener at all (ss -H -ltn inside only private namespace).
Distinct nonroot gate-like child with permitted group connects from
outside namespace over filesystem UDS and gets synthetic /health200;
other UID/group and same gate UID with wrong group fail EACCES
while directory searchable. Default/same namespace invocation
refused. Numeric child credentials set via setpriv only, no user/
group/account configuration modified. Normal and ASan/UBSan/LSan
fixture passes (prebuilt installed LWS), rerun on exact detached
worktree after connector session recovery. This proves socket
capability, not application raw gate or production deployment.
Root, owner/authorized group or compromised gate can bypass.

Preferred future boundary with explicit review: per-role filesystem
Unix listeners only, no simultaneous direct TCP backend. Distinct
gate and service UID/GID, dedicated socket group containing only
those identities, parent directory not writable by clients/gate,
neither abstract socket nor world-writable socket. Gate receives all
external AND internal HTTP callers needing raw routing; existing TCP
port callers can point to gated listener instead of direct backend,
with original auth. Do not grant every same-UID service/worker/host
container direct socket access or treat loopback as exclusive gate.
Existing CLI supports host:port only; actual UDS config, path/
ownership lifecycle, role call sites/health checks and proxy
integration require separate source-first implementation.
Full PrivateNetwork switch would break existing DB/internal/model/
egress TCP dependencies unless redesigned; UDS-only ingress would
not remove legitimate outbound access. Acceptance: gate alone can
reach protected backend; remote, other local UID/group/container
and direct TCP cannot; actual H1/H2 malformed requests via every
public/internal alias cause no mutation and valid authorized
requests preserve original behavior. Production unchanged.

### Distinct worker-facing and backend-only Unix ACL capability

Follow-up private probe adds a second filesystem socket using the
already installed socat, running in a separate isolated net namespace
as a dropped synthetic gate UID. This is a byte relay **only** for
the /health capability test, not a raw-aware gateway or authentication
implementation and never a production option. Backend socket remains
root-owned parent directory, daemon:nogroup 0660; relay has a distinct
primary worker-facing group and supplementary backend-only group,
worker-facing socket mode0660 in gate-owned 0710 directory. Distinct
synthetic worker UID/group can reach /health through relay, but
cannot connect directly to backend; unrelated identity denied both.
Gate can connect backend via supplemental group, not shared worker
gid. Worker cannot unlink/replace gate socket or backend socket;
gate cannot unlink backend socket in root-owned directory. After
relay bind, ss inside its exact disposable namespace confirms no TCP
listener, just as for backend. Normal and ASan/UBSan/LSan fixture
runs pass; no groups/users changed (setpriv child identities only),
no listener outside temp filesystem, no package install.
This demonstrates concrete group separation even for worker callers.
It does NOT give a security boundary if gate and backend share the
same broad videoroll uid/group, or if worker is granted backend group.
Future real gate must enforce raw route and original auth before
forwarding; socat proof is intentionally no such gate.

## Actual C exclusive filesystem listener candidate (cb148b8b base)

Source reviewed before changing listener setup: `src/app/config.c` generic,
egress and SAU configuration loaders, `src/main.c::run_role`, `src/http/server.c::vr_http_server_run`,
installed LWS 4.3.5 public `LWS_SERVER_OPTION_UNIX_SOCK` / iface and
existing isolated `raw_ingress_uds_probe`. Tracked Rust role and Nginx
configuration read: no live config or credentials. The shared actual C
listener now has an explicit opt-in `VIDEOROLL_V2_HTTP_SOCKET`. The
selected role TCP bind environment variable must be entirely absent
(even an empty explicit value conflicts). Default TCP behavior unchanged.
The generic app, standalone Bilibili/subtitle/YouTube, egress and SAU
roles retain exact existing auth and handlers; no new route, mutation,
network or secret access. Worker CLI has no listener. The existing
config-check reports lexical socket selection only, not runtime ACL proof.

The candidate accepts only an absolute ASCII filesystem .sock path with
nonempty ordinary segments, no dot/dot-dot/repeated slash, abstract name,
control, backslash, or length >= platform sockaddr_un.sun_path. Backend
startup must run nonroot uid/gid, walk every directory component using
openat O_DIRECTORY|O_NOFOLLOW; each ancestor root- or backend-owned and
not group/other writable. Dedicated immediate parent must be backend
effective uid/gid, exactly0750, empty, no access/default POSIX ACL, and exclusive
nonblocking directory flock held through listener lifetime. Reject any
pre-existing leaf including stale socket, file and dangling symlink, never
intentionally unlink arbitrary pre-existing entries. Dedicated parent lock
serializes cooperating C starts even with different leaf names. Use local
POSIX filesystem (/run preferred) and trusted mount topology; root, role
owner, same UID or mount-capable actor is outside this boundary. No claim
against privileged or noncooperating same-owner path replacement.

The installed library option sets iface to the filesystem path and port0
with UNIX_SOCK, no simultaneous/alternate TCP listener and no fallback.
Trace of the real LWS 4.3.5 listener showed it unlinks the absent path
twice before bind and chmods the new socket to0660 internally, regardless
of restrictive process umask. Therefore hold directory FD/flock, require
the empty dedicated parent and hide it at0700 before library creation.
Create under umask0077 and restore the original process umask immediately
(before event loop/deferred jobs). Verify actual socket owned by backend
uid/gid, initial mode0600/0700/0660, absolute and held-directory inode
identity, no ACL, then chmod0660 without following symlink and reverify
inode/owner/mode/ACL. Only then publish parent0750. The gate group cannot
traverse the hidden directory, replace the protected socket, or connect
without dedicated backend role group membership. If verification fails,
destroy context and refuse startup; restore shared parent traversal only
if the held parent is proven empty. Otherwise keep0700 for operator
inspection; never retry TCP. On shutdown installed LWS automatically
unlinks its path; if it leaves a residual leaf, remove only exact verified
owned socket inode in held parent; if directory is not empty hide and
fail. Library's own unlink is protected by trusted owner/root and held
directory lock, not proof against malicious same-owner/root changes. A
crash can leave stale path, and interrupted startup can leave parent0700;
administrator must inspect the exact stopped role, then clean/recreate
its dedicated parent. No automatic stale removal or untrusted directory
permission widening. Dedicated role UID/GID and distinct gate supplemental
group must be arranged externally, excluding worker and other local
identities. No users/groups/systemd/Caddy/production changes in this batch.

Fixture `tests/http_uds_actual.py` runs actual C egress (no DB, no
transport since /fetch still501) with a generated /run directory and
numeric dropped child identity in private empty net namespace. Tests
startup refusal, access/default ACL, ownership/permissions, concurrent
startup gate/worker probes, gate-only Unix-socket reachability, no TCP listener, second-start/stale refusal, auth and
graceful/crash cleanup. Direct encoded /health alias remains accepted;
UDS by itself is explicitly **not raw ingress correction**. Other actual
HTTP roles share the implementation; need their own isolated DB-backed
acceptance, Caddy raw guard and deployment review. The existing
trusted-proxy/source-IP logic uses a TCP peer address, so UDS health
does not establish worker local-enroll/proxy-source-IP semantics. Do not
blindly trust forwarded data or claim that these are qualified.

### Remaining ingress topology / reusable config contract

* The tracked `deploy/rust-native/run-role.sh` binds API18080, Bilibili18082,
  subtitle18083, YouTube18084, egress18086, SAU18087, worker has no listener.
  Existing dependent worker readiness checks explicitly target these
  TCP ports; retain compatibility only by placing per-role raw gates on
  those old loopback addresses before pointing clients at the C sockets,
  with distinct role listeners. Do not give workers backend socket groups.
* Public raw gate must be **first ingress** before Nginx rewrites; make
  Web upstream reachable only through gate-owned endpoint, or implement
  equivalent pre-normalization admission there. Tracked Nginx maps
  /api/*=>/api/v1/*, preserves /api/v1 and /render-workers/v1; separate
  /api/render-workers/v1 original alias via native worker router. Do not
  accidentally expose /api/v2, /api/v1/render-workers or private HMAC
  and desktop routes. SPA, ffplayout and noVNC remain separate. Nginx
  internal /internal/desktop-auth rewrites to fixed /desktop/authorize
  with scoped grant and resource; never allow public access to that
  control endpoint or trust client X-Original-URI/desktop grants.
* Generate per-role method+raw literal pattern allow-list from explicit
  audited concrete routes, not broad catchalls and never from decoded
  path. Parse first literal '?' as separator once. Typed dynamic
  parameters must have reviewed exact grammar; previous generic ASCII
  plus percent-encoded UUID experimental guard is conservative and not
  full device catchall/provider/Unicode legacy compatibility. Hold
  unqualified routes explicitly. Do not reconstruct normalized target
  and present it as original; downstream original auth still enforced.
* All caller paths need raw-gate coverage (public browser/login/health,
  both worker roots/enroll/claim/artifacts Range/output/progress/heartbeat,
  HMAC services/egress/SAU, local worker and readiness paths, WebSocket
  and task multipart cover/video). Actual Caddy H1 and H2C fixtures proof
  is not TLS/H2/H3 proof. Use isolated TLS certificate+client, explicit
  negotiated protocol checks, no fallback, no real DNS/ACME, and assert
  raw alias no-write snapshots across transports and direct bypass
  EACCES/absence. If any preceding proxy/CDN/Tunnel normalizes raw target
  before gate, the proof is invalid and deployment still blocked.
* Confirm actual path/role separation, upload/stream/Range, timeout,
  disconnect, duplicated auth header, forwarded-header regeneration
  and local-enroll/source-IP semantics before cutover. Privileged root
  and compromised gate can bypass; user/gate group and socket parent
  properties alone are not network or application authentication.

Actual evidence on exact cb148b8b worktree: independent full Debug CMake
-j1 job wc_job_YrXveBVzf7Sg-Tm6 exited0; inventory 217, 153 implemented,
32 partial, 73 allow-list, 0 verified (base predates separate HMAC route
change). First actual fixture wc_job_wgzcXR3qksYtOrSJ failed closed because
LWS itself chmods0660 before return. Private strace confirmed initial
unlink/bind/chmod; revised hidden-parent publish barrier then passed
strict rebuild+actual noDB fixture wc_job_ndcfaK7m8wA8OR_- exit0. Concurrent
startup gate observed hidden mode twice, reached socket only after
publication; worker observed hidden twice and all 6513 attempted connects
denied. No TCP listener in the exact child empty network namespace; both
ACL fixtures tested, no group/users installed; regular file, nonempty
parent, symlink, stale socket, concurrent same-directory second start
and wrong mode/ownership rejected. Normal shutdown removes socket, kill
leaves stale socket which is refused. Separate successful private strace
showed flock -> fchmod(parent0700) -> umask077 -> library AF_UNIX bind and
chmod0660 -> restored umask -> held/absolute inode+ACL verification ->
fchmodat2(...,0660,AT_SYMLINK_NOFOLLOW) -> fchmod(parent0750) -> library
unlink on SIGTERM -> absence observed. Actual /fetch unchanged401/403/501
with synthetic HMAC, encoded /health alias still reaches200. This is
exclusive bind capability evidence only, not raw-path admission, all-role
network acceptance or production deployment.

Additional fixture job wc_job_dJhpsD6DfPXXtryk exit0 included wrong parent
GID and SAU config conflict/read-only refusal before DB access (API
config-check default TCP unchanged). The final source also initializes
stop flag before installing handler, so stop during bind isn't reset
after publication; when seen while hidden, destroy and restore only
empty parent. Exact final rebuild+noDB actual job wc_job_7m64Q-ob_TG86I-n
exit0, gate hidden observation1 and connect after 248 attempts, worker
6583 attempts all denied, all contract statistics unchanged. Crash after
verified publication tested; interruption while hidden is a documented
fail-closed recovery condition, not a separately injected fixture.
