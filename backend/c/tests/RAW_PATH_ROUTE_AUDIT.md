# Raw path admission audit — 5429b916

This is an ingress compatibility and security audit, not a certification
of all route implementations. Verified repository base
`5429b916d4511aa8b4852a373081c582b84a15f6`; the attached
`RAW_PATH_ROUTE_AUDIT.tsv` has one row per 217 original catalog routes,
including method, service, template, migration status, parameter class,
candidate policy, ingress surface and original Rust route declaration
anchors. Rust route templates were matched by their literal and parameter
shape (including nested native/legacy render-worker aliases); duplicate
anchors may represent a second mounted route or test declaration. The
tables classify path arguments, not all body/authorization/state behavior.
The C migration status remains the project's own measured state, not a
claim of raw-wire verification.

| Path class | Total | Implemented | Partial | Not started |
| --- | ---: | ---: | ---: | ---: |
| Literal/static | 111 | 65 | 4 | 42 |
| UUID-only parameters | 82 | 57 | 5 | 20 |
| Browser gateway catchall | 11 | 0 | 0 | 11 |
| Platform enum | 6 | 1 | 0 | 5 |
| Provider string ID | 3 | 0 | 0 | 3 |
| Model directory name | 2 | 0 | 0 | 2 |
| Worker artifact role | 1 | 1 | 0 | 0 |
| Render device catchall | 1 | 1 | 0 | 0 |
| **Total** | **217** | **125** | **9** | **83** |

The original 72 service-native adapter catalog rows enter a distinct
internal-service authorization boundary, not just the browser
orchestrator surface. The current synthetic Caddy experiments exercise
only the browser/orchestrator API and two worker protocol aliases.
There is also a standalone SAU publisher and egress gateway. Apply a
proven raw admission policy to every exposed entry, not merely one
browser reverse proxy.

## Original path contracts and callers

### Ordinary and UUID routes

The original Rust router matches literal segments before percent
decoding parameter values (Axum Path extraction). UUID parameters
include task, asset, render worker/execution/enrollment, source, alert,
subtitle/dubbing/publish job, dictionary source/entry, agent run,
knowledge item, social account and login session. Source anchors in the
TSV link the concrete Rust route declarations, including the native
worker Output/Artifact and cancellation endpoints. Canonical IDs are
generated as text from Uuid; frontend API callers generally interpolate
these ordinary canonical IDs. The current Caddy proof allows complete
UUID lexical segments, including once-percent-encoded ASCII UUID bytes,
not encoded static route names. Several C handlers still only accept
canonical 36-byte UUIDs after LWS decoding; ingress admission of a legal
Rust spelling is not a statement that all C UUID extractors accept it.

Literal endpoints must not become different valid endpoints via
encoded static letters, repeated slash, dot segments or escaped
separator. A real standalone LWS request normalized into the stop
mutation; no parsed-path-only heuristic can detect it after LWS has
lost the raw bytes. The previous production acceptance gate still
fails for unrestricted standalone C. Caddy's conservative raw syntax
allowlist fails closed for unexpected encodings but does not replace
the backend route registry or authorization: ordinary syntactically
safe unknown routes still reach backend rejection (404/501). For
production, audit actual aliases and allowed methods as well.

### Browser gateway versus internal service

`rust/src/browser_gateway_v1.rs` explicitly tokenizes raw path into
segments, percent-decodes them for admission, rejects decoded
slash, backslash, percent, dot components and control characters, and
requires a concrete method/path allowlist or native extension. It then
forwards the **original request URI** (not reconstructed decoded path)
with original method, query, headers and body to the native router.
The original /bilibili, /subtitle and /youtube wildcard templates are
not permission to pass arbitrary catchall URIs to the service.
The separate `legacy_service_v1.rs::Boundary` uses a per-service
method/path inventory and HMAC-derived internal token, on the original
path shape. It does not authorize browser callers to bypass the
concrete service allowlist. This distinction matters for the 72 direct
adapter routes and for future internal admission policy.

### Render-device catchall (implemented)

Rust `render_management_control_v1.rs::device_update` takes
`Path<(Uuid,String)>` via `{*device_id}`, with ≤256 UTF-8 bytes,
exact comparison to advertised resources/capabilities and locked
disabled-device label update. It is not a filesystem path.
Native management rejects device scheduling; the legacy path is
enabled only with the existing explicit V1 control authorization.
The frontend `src/web/src/api/renderManagement.ts:87` applies
`encodeURIComponent(deviceId)`. Actual Windows worker
`native/windows-render-worker/src/hardware.rs` emits
`software:cpu`, `qsv:intel`, and `nvidia:<GPU UUID or gpu-index>`;
the colon is percent-encoded by the browser. Arbitrary advertised
legacy IDs may contain UTF-8, punctuation, percent and slash.
Double decoding in the old C handler selected a distinct advertised
device when an encoded percent was followed by hex; see separate
commit 24a5cd7 and actual differential test.

Candidate: add **only** an exact raw literal PATCH
`/api/v1/render-management/workers/<canonical UUID>/devices/<single segment>`
exception to the conservative gate, with ordinary URI bytes or valid
percent escape triplets in its final segment. Reject raw encoded slash,
backslash, C0/DEL and leading encoded dot; reject literal leading dot
in this exception. The static route prefix is not percent-decodable.
The previous general gateway deny rule is unchanged except where the
typed exception is true. LWS decodes exactly once; the C decoder now
uses ICU UTF-8 validation without a second decode. See non-production
`caddy_device_raw_path_experiment.py`, which requires the reviewed
`caddy_raw_path_ingress_experiment.py` from f14cf1d and device fix
24a5cd7. Actual Caddy 2.11.2 verified Debian package in isolated private
namespace, H1 and H2 results:
- Existing 16 malformed POST rejection cases, seven UUID spellings,
  true query and public/worker/auth cases remain passing per protocol.
- Eight encoded single-segment advertised devices disabled exactly
  (software/qsv/Nvidia encoded colon, literal percent/percent-looking
  escape spelling distinction, Unicode and punctuation) and a safe
  literal hierarchical catchall `linux:/dev/dri/renderD128`.
- Eleven malformed/blocked encoded separator/dot/control cases,
  encoded static prefix and wrong method rejected without row/clock
  change; unauthorized valid encoded ID returned 401.
- As intended, the browser's encoded slash version of an advertised
  `linux:/dev/dri/renderD128` is **still blocked**. Arbitrary
  slash/dot-bearing device IDs need a trusted typed raw-tail policy;
  do not globally allow encoded slash. A viable future design is an
  exact ingress route that preserves the raw device tail as data,
  forwards to a fixed safe internal route and validates one UTF-8
  decode, length and original worker ownership in the backend. It
  requires an authenticated private ingress boundary, overwriting or
  removing any client-supplied raw-target metadata and never using
  that metadata for route selection. No such header or new production
  endpoint is introduced by this experiment.

### Other non-UUID paths

- Platform enum: `publish_platforms.rs::safe_platform` accepts exact
  bilibili/douyin/xiaohongshu/kuaishou; sidecar social routes exclude
  bilibili. Actual original Rust PUT /settings/publish/platforms/bilibili
  and /%62ilibili both returned 200 in isolated PG fixture. Our current
  raw base proof admits literal ordinary platform names but rejects encoded
  letters in non-UUID segments. Frontend `SettingsPublishPage.tsx` uses
  literal values. The extended experiment provides a narrowly typed
  exception at exact literal PUT `/api/v1/settings/publish/platforms/`
  and only the four complete enum values, with each exact lowercase
  letter allowed literal or its percent-encoded ASCII octet (upper or
  lower hex digits). No slash/dot/alias or encoded static segment can
  become a handler. The Rust `safe_platform` checks exact string after
  Path extraction, checks SAU opt-in, then locks and increments settings
  version transactionally; C `known_platform` and the service advisory
  lock preserve this behavior. `publish_platforms_differential.py`
  covers the admitted URI forms and database versions in both SAU gate
  modes. Actual Caddy 2.11.2 HTTP/1.1 and HTTP/2 h2c each passed
  all 16 literal/partially/fully encoded forms, eight malformed paths,
  encoded static prefix and wrong method rejection, unchanged full
  persisted row (including update clock) on rejection, unauthorized
  request and SAU conflict. The preceding UUID/device/namespace tests
  also passed. This exception is not a blanket policy for the three other
  platform path handlers; each route and authenticated side effect
  still needs its own audit and proof.
- Worker artifact role: Rust remote_render routes use
  `Path<(Uuid,String)>`, check authenticated enrolled execution/lease,
  then exact role from committed RenderSpec. Original generated roles
  include input/ass/srt/audio (normal and dubbed handoff). Windows
  worker formats role literally in a URL from the spec and preserves
  range/output fence semantics. Literal role passes raw gate; encoded
  non-UUID role (e.g. %69nput) is conservatively denied by the base
  policy. `caddy_artifact_raw_path_experiment.py` adds a typed exact
  candidate for the four generated roles in native `build_spec` and
  `media/dubbing_handoff.rs`, with case-sensitive exact literal/escaped
  ASCII characters only, canonical UUID, GET, literal worker roots
  `/render-workers/v1` and `/api/render-workers/v1` only. It leaves the
  existing general rule unchanged and does not admit arbitrary encoded
  role data. Rust `ArtifactSpec.role` is String rather than enum; a
  stored legacy spec can contain a different role, including a slash or
  literal percent. That wider domain is a cutover blocker, not an
  assumption that all stored specs match generated vocabulary. The direct
  C worker artifact path parser now accepts all nine tested Rust UUID
  forms, including simple/braced/URN and escaped variants; see
  `worker_artifact_uuid_differential.py`. The typed proxy candidate still
  allows canonical UUID only when the role also uses escaped characters;
  those additional UUID/role combinations need proxy qualification.
  Actual Caddy 2.11.2 HTTP/1.1 and HTTP/2 h2c on both worker roots
  each passed 12 URI forms, full and partial Range bytes, exact media
  headers (content type/length, accept/content range, nosniff),
  unauthorized/wrong owner and expired lease, invalid Range, missing
  role and all malformed raw separator/control/static cases. Execution
  row unchanged by reads and blocked paths. Direct Rust accepted
  `custom%3Alegacy` and `in%2Fput` in synthetic committed spec, but
  candidate blocked both; literal `custom:legacy` still matched exactly.
  Previous base, device, platform and namespace checks also passed.
  Actual output multipart gateway, large video transfer and disconnect
  tests remain required. Direct backend binary Range/lease tests alone
  do not establish reverse proxy qualification.
- Provider ID: frontend translate.ts uses encodeURIComponent; browser
  gateway `valid_provider` requires 1…128 ASCII [A-Za-z0-9_-]. Existing
  generated IDs are UUIDs or literal builtins legacy/index_translate;
  browser normal callers do not require other encodings. Original
  direct internal subtitle provider write/lookup uses Path<String>;
  update accepts nonempty ≤128 bytes, remote-model lookup likewise,
  delete exact stored identity. This internal route accepts a broader
  string domain than the browser admission policy, so do not assume
  browser constraints for internal parity. These three path routes
  remain not_started in this audit snapshot.
- ASR/embedding model directory names: Rust trims and requires
  1…64 bytes with alphanumeric first and ASCII alphanumeric/._- rest.
  Frontend SettingsASRPage encodes m.name; valid ordinary name
  alphabet does not introduce escapes. The original listing can
  display existing directories that do not satisfy removal validation;
  decoded whitespace trimming is not equivalent to arbitrary model
  identifiers. Actual isolated original Rust DELETE /subtitle/models/download
  returned 405 and retained a fake model directory, whereas DELETE
  /subtitle/models/%64ownload returned 200 and deleted that fake
  directory. This demonstrates raw static-vs-dynamic method priority:
  static POST download/upload (ASR) and download/list (embedding)
  overlap dynamic DELETE name. C method-first route matching would
  need a specific migration audit before enabling these currently
  not_started handlers. Do not generically decode an encoded literal
  into a static mutation. A reserved-name policy or typed raw route
  admission must be explicitly agreed and tested.

## Deployment boundary and remaining tests

The existing repository deployment Nginx template
`deploy/rust-native/nginx.conf` maps external /api/ to upstream /api/v1/
using proxy_pass with a URI. A raw gate must operate **before** any such
proxy rewrite/normalization. The experiment used canonical backend
/api/v1 paths only; audit public browser /api aliases, /api/auth and
/api/v1/auth, root /health and /ready, WS /ws/events (not migrated), and
both /render-workers/v1 and /api/render-workers/v1. Original native
worker router mounts exactly these two worker roots; C's generic
/api/v1 contract stripping also deserves explicit alias scope review.
Windows worker normalizes configured URL to /api/render-workers/v1
unless already specifying that worker suffix, so worker direct endpoints
can bypass the browser's ordinary API alias and must be routed through
the same raw boundary. Server-to-service HMAC paths are also separate
from browser authentication.

Caddy's official original URI placeholder, CEL raw matcher and
HTTP/2 h2c behavior are proven in both experiments, using only
private loopback/unix fixture sockets and a distinct network
namespace. Production is not approved: both direct and proxy ingress
paths must be qualified for all actual aliases and route methods,
complete device catchall preservation or explicitly agreed constraints,
typed platforms and roles, non-UUID provider/model routes as they
migrate, real authenticated worker claim/artifact Range/output upload,
task multipart cover/video uploads, large bodies/streaming, disconnects,
HTTP/2 TLS, HTTP/3/WebSocket if used, and sidecar/internal services.
A raw parser gap cannot be repaired by trusting unverified forwarded
headers or matching already normalized URI text. No live proxy,
production service, binding, network config or credentials changed.
