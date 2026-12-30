# B172 private desktop grant listener integration (source-only)

This document records the isolated fixture design. The V1 HTTP adapters
are described in [Desktop authorization](DESKTOP_AUTHORIZATION.md).

Base reviewed wave 92343a65; B93 shared service and original rust/src/desktop_grants_v1.rs create/cookie/check/authorize, auth.rs, api.rs legacy router and root authorize path. No active authority, listener registration, server change or route status. Independent hard-false private listener authority before DB/credential access, no constructor or externally supplied gate. Existing B93 fixture entry wrappers unchanged and do not mint production authority; shared SQL/policy functions retained.

Exact literal POST /api/v1/desktop/grants, GET /api/v1/desktop/authorize and GET /desktop/authorize only. V2 and encoded/dot/other aliases held. Future trusted raw listener must independently establish H1/H2/H3 raw target and method, exact ordered original Cookie headers including duplicate/absence semantics, body framing, trusted dedicated proxy identity and overwritten singleton X-Original-URI/desktop grant/resource fields; headers are never authority. Literal query variants held conservatively. Incoming GET body held. No internal-token substitute. Existing B93 stricter duplicate and malformed forms remain held.

Issue: one-use request, bounded copied ordered Cookie headers and immutable listener secret snapshot, header-phase cookie-only auth BEFORE body intake, monotonic deadline and cancellation between operations, cumulative 4096 actual bytes, complete framed body, auth again before existing typed JSON/DB issue core; abort clears ticket and never inserts. 100 is internal accepted-chunk sentinel and not a wire status. Failed body intake maps 413 as original to_bytes error, no new parser. Exact typed token/desktop_type/resource_id/expires_at/reconnect_limit receipt from actual B93 committed insert, static public error detail. No plaintext token beyond successful response; no logging, zeroize owned secret/body/reply buffers, yyjson/libpq internal copies and secure transport still qualification holds. Once issue core invoked, effect_attempted and consumed ticket even on failed allocation/disconnect/uncertain commit; no automatic replay.

Authorize consumes the opaque request once and only dedicated proxy scope, no read of body, identical B93 cookie auth before scope check, locked DB ownership/reconnect expiry/commit; 204 no body, 403 can durably mutate status, effect_attempted even on unknown receipt. Future raw listener must keep ticket/proxy ownership and off-loop bounded worker lifetime, cancel/close/drain rejected body, prove complete ingress and credential-owner epoch, qualified DB lock/timeout/commit and response confidentiality; no actual integration or real DB/socket/credential/process/test/build. Realtime V1 existing B77 unchanged; V2 still needs original outer preupgrade authorize + inner cookie/origin close sequencing without LWS normalized alias or blocking event loop, no fake WS handshake. Inventory unchanged.
## Qualified private H1 issue source

`VR_WITH_DESKTOP_PRIVATE_H1=ON` and an exact reviewed libllhttp version
build (as a separate noninstallable target) `vr_desktop_grants_private_h1`.
This is a real single-request owner, not the ordinary API route or a
public listener: it accepts one already connected **unnamed AF_UNIX
socketpair** FD directly from its same-UID/GID parent, verifies actual
SO_PEERCRED and private loopback-only network namespace, and rejects all
production database/secret configuration. It provisions only a disposable
`/tmp/vr-b93-*` PostgreSQL Unix socket with exact DSN syntax, root/socket
identity and fixture marker, verifies local DB/session identity and
fixed 3s statement / 250ms lock deadlines. The only secret is the existing
synthetic fixture secret. No raw user fields grant authority.

Pinned strict llhttp callbacks and physical contiguous header spans admit
only literal HTTP/1.1 POST `/api/v1/desktop/grants`, canonical Host and one
Content-Length. Cookie field order is retained independently; service
headers do not authenticate. Header phase reads one byte at a time and
runs shared cookie-only auth before body intake; 4096 body bytes maximum,
exact parser completion and no immediately queued extra bytes are required.
The owner checks peer/socket/DB identity and deadline before issuing;
shared issue logic re-authenticates and rechecks the owner immediately
before the actual INSERT. Only the actual committed affected-row receipt
is serialized, directly to the private socket with `Cache-Control: no-store`.
No application retry after uncertain insertion, no credential/token logs,
and owned frame/response buffers are cleared. Three collision attempts
remain the original known zero-row behavior. Lost acknowledgement may
leave an active grant until expiry; do not retry automatically.

This positive controller does **not** activate the
regular orchestrator route, B172 private listener authority or actual
TLS/proxy/noVNC. It deliberately holds H2/H3, chunked/Expect, unusual
header bytes, query/alias and incomplete/extra framing. Synchronous libpq
transport failure can outlast the statement time budget and is not a
confirmed rollback. Cookie/credential owner epoch over production remains
unqualified. Only the POST source inventory becomes `partial`, still
`inventory_only`. New isolated differential source
`tests/desktop_private_h1_differential.py` compares actual Rust HTTP/DB
rows, signed cookie order, auth-before-body, raw framing, disconnect and
injected SQL rejection, with private owner and exact artifact hashes.
Neither the target nor fixture was built or executed in this wave.


### Private delegated authorization source (not runtime verified)

The exact two GET authorize paths are now accepted only with a distinct
inherited, unnamed AF_UNIX control socket from the direct same-UID/GID
fixture parent. Its bounded three-field binary scope record is read after
cookie preflight, separately from HTTP. All client HTTP scope headers are
rejected, including duplicate or empty headers. The parent fixture supplies
the synthetic proxy-authoritative original URI/grant/resource; this is not
a deployed trusted reverse proxy or proof of real header overwrite.
No body, alias, query on authorize endpoint, or pipelined request is accepted.
Shared policy/row-lock authorization returns actual 204 without body, or
403 with the corresponding committed expiry/revoke/exhaust transition.
The generated marker is locked inside the same transaction; peer and absolute
DB path/socket identities are checked before row lock, before mutation,
and before commit. A lost receipt is never retried. The normal listener
remains disabled, and GET inventory is partial/inventory-only. Real trusted
proxy provenance, cookie epoch/config rotation, raw ingress integration,
transport uncertainty, and hardened isolated fixture process/trace/PG
cleanup are HOLD pending independent runtime qualification.

Postcommit and final response qualification are independent fences. If the
parent/socket/path identity or deadline changes during commit, the committed
effect cannot be rolled back or retried. No token or successful authorization
is disclosed after the failed guard; the private connection closes. The
fixture is still HOLD for runtime execution until process-group/trace and
disposable DB cleanup have been independently hardened and checked.
