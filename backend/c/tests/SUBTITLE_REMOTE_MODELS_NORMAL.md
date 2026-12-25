# B85 remote provider catalogue transport

Source-first review: `subtitle_remote_models_v1.rs::{remote_models,
remote_endpoint,pinned_client,public_ip,parse_models,model_details}`,
`providers.rs::{read_catalog,decode_secret}`, `secret_compat.rs`,
`subtitle_providers_v1.rs`, original auth/browser/parity routes and
`src/web/src/api/translate.ts::remoteProviderModels`. Every stored provider
type uses the same saved OpenAI-format catalogue endpoint. GET is read-only,
no catalogue/model write or actual inference.

Normal C removes the previous unconditional HTTPS 501 hold. Retain bounded
read-only REPEATABLE READ catalogue projection (saved base/key same snapshot,
lane dropped before DNS/HTTP). URL canonicalization remains conservative:
ASCII-clean, no raw credentials/query/fragment/percent authority, fixed
v1/models suffix, exact HTTP test-policy only 127.0.0.1 literal when compiled
Debug fixture. Normal HTTPS only; no test flag opens HTTP in production.

For a syntactic domain, a bounded self-exec of the exact running C executable
(/proc/self/exe, internal pre-config/DB command) receives validated ASCII host,
numeric port and expected parent PID. Fixed binary address-only frame, empty
environment, stdin/stderr /dev/null, stdout owned pipe, closefrom after dup.
Linux parent-death guard and expected parent check before resolver work.
getaddrinfo AF_UNSPEC SOCK_STREAM numeric service; all answers must be public,
dedup max16, no scoped/private/mixed/malformed/empty/excess sets. Parent also
independently re-vets frame and each address. Five-second monotonic deadline,
cancellation and exact own waitpid/kill/reap with no signals to reaped or
uncertain children; no detached DNS worker/thread lifetime. Kernel-level
uninterruptible operations cannot guarantee immediate kill/reap. Service
HTTP deferred jobs already own refcount/cancellation and cap two workdir
workers per listener; cancellation/drain includes the resolver and transfer.

Only after complete destination proof decode saved credential with existing
secret compatibility, clear token and header/ciphertext buffers. Curl per
request nonexpiring exact hostname/port resolve list includes all vetted
addresses, opensocket additionally verifies actual sockaddr and port before
dial, strict TLS cert/hostname, no proxy/follow redirect/unrestricted auth,
HTTP GET only. Trusted normal platform CA configuration, no request-controlled
trust override. Five-second connect/15-second transfer budget, 2MiB response
header/stream bound, existing serde-like model projection takes first500
and sorted first200 IDs/metadata. Existing URL/path ID restrictions, input
numerical/JSON edge bounds and finite DNS timeout are conservative holds
relative to Rust. No production config/deployment, provider/account/key,
real DNS/proxy/network/model, raw-ingress or contract_verified claim.

Private actual fixture: own no-route lo-only network namespace and
recursive private mount namespace, fixed local synthetic public-classified
addresses aliased on lo only, RO private hosts/NSS/resolv and normal libcurl
CA directory with generated synthetic CA, nscd absent or isolated. Local UDP
53 responder only recognizes fixed synthetic NXDOMAIN/slow query, drops the
slow name (no forwarding/recursion); no external DNS. Actual Rust and C
Debug HTTP literal loopback test-policy comparisons both browser/internal
HMAC, plus exact normal flag-off HTTPS loopback rejection. Separate normal C
actual HTTPS via private CA/SNI/Host; domain, literal, wrong CA/hostname,
mixed and >16 DNS, unauthorized/credential errors, redirect/body limits,
HTTP errors and 15s timeout. Real Rust native webpki trust cannot accept
the fixture CA; no actual Rust normal HTTPS-success parity claim. Exact C
normal HTTPS transport qualification is independent of loopback test build.
Two held normal requests fill existing workdir limit, third exact busy,
health while blocked, client closes and recovers before synthetic holds
release. Slow DNS query cancellation: exact child kill/reap from trace
before subsequent successful request. Full unchanged private PG all-table
digest. Exact container/image/label/network/RW bind+root/socket startup
final ownership pre readiness/migrations, source/helper/artifact fences,
exact own process/trace/PG absence and temporary inode cleanup; trust mounts
and aliases only restored after all own process/trace/PG cleanup confirmed,
otherwise retain private evidence.

## Qualification

- Exact private base `22194ad40d34b4822d3d686b2231d937c999f037`, reviewed
  tested pre-status dirty SHA256
  `e88dbe7c6b80b602d95d413d54e3e18b79a8aa775c755799753d206160ab5595`
  (stable patch `569d2e4a86d9be5f8077722b47c9e9f541bc7594`).
  Runtime resolver SHA256 `bf046f8d2a87214df00fd337d5e78dc057cf015fe92a68b845a2946e28854be5`,
  catalogue SHA256 `81d901ef41cc752a886c9f9dc42d52efd9a9230807f23beb79ce9de5501d7aa4`;
  retained actual fixture SHA256
  `73cb054342ee71b21c019b28ca73e6b81ebf1bf7f50b050cc748ac3f7bea8f3a`.
- Sequential offline C17 Debug normal and separately compile-gated
  loopback build terminal0 `wc_job_azI1cTirkxNvq1XF` with static
  audits 217 routes, 165 implemented, 33 partial, 19 not started,
  0 contract verified on the private pre-status base. Normal executable
  SHA256 `72f07e2a82c75235a5d4c566f351d5862a580e5748f6b02e4f872b14ffb5cee9`;
  loopback SHA256
  `414a300fbed99321f2336eca87baa864573f459003634340b7af4124fcc68a24`.
  Original Rust executable SHA256
  `9a1e6b1b4d35d5d0f35c94174af7edcf3ba76d4108bbfcf89aea953a73e4a38d`
  from `8c265a10d8cf5ad646abe5a055201677ab93a3a2`. Source delta is unrelated
  Bilibili-only; original closure and four borrowed fixtures pinned.
- Actual isolated `wc_job_kMCeMb-m9CYvQLic` terminal0: **24** actual
  Rust/C wire groups across browser/standalone HMAC (including original
  Rust flag-off private HTTPS refusal), **34** actual normal C HTTPS
  groups. Full isolated PostgreSQL unchanged; genuine fixture-local TLS
  successes, verified domain/literal/Host/SNI/credential transmission,
  wrong certificate/hostname/no-auth refusals, mixed/excess DNS and
  NXDOMAIN, bounded HTTP/body/timeout/redirect, explicit two-held
  concurrent requests, busy/health, client-close cancellation and
  subsequent recovery, exact slow DNS child kill/reap before recovery.
  Trace verifies only admitted fixture destinations, exact child argv and
  process lifetime; no actual external DNS or provider. stderr included
  migration NOTICE and two expected synthetic TLS BrokenPipe disconnect
  tracebacks, not zero stderr. Exact source/artifact before/after fences,
  private PG/process/responder/alias/mount/temp cleanup passed.
  Separate read-only absence verified new PG name/label and process/root
  absent, host lo has no synthetic aliases and PID1 mountinfo no fixture
  root. Native Rust successful HTTPS using its real built-in trust
  configuration was **not** demonstrated by the synthetic CA; actual
  normal C TLS qualification is explicitly separate from genuine Rust/C
  HTTP comparison.
- Independent source and actual result review authorizes only the
  remote-models GET inventory status partial to implemented, retaining
  inventory_only. Not a live production-provider observation, complete
  Rust/C TLS trust parity, raw path equivalence, real DNS/credential/
  model/account operation, deployment, or contract_verified. Final
  integrated current-main coverage must be audited separately; the
  private-base count is not claimed as the latest main result.
