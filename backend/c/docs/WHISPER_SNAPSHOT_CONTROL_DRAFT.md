# B112 Whisper model proxy and snapshot source control (source-only draft)

Explicit parent B104 46ad8a448cf515959ed93d943888a0d4c724e200 (B96/B92
shared pinned destination transport). B109 independent incremental manifest
ledger/virtual finalization 227370afb2df83e147093cc0e6286f9408ff9245
is a separate intended dependency; no duplicate stream ledger or virtual
finalizer here. No build, tests, real network/credential/model/FS, target
activation, API status change or production switch.

## Proxy probe

Original rust/src/subtitle_model_proxy_v1.rs Request Option<String> fields,
typed object or exact 2-field sequence; trim default URL
https://huggingface.co/robots.txt; invalid host evaluated before persisted
model_download_proxy; explicit empty proxy disables saved proxy and null/
absent inherits. Rust uses real GET, not HEAD, with 20s, no environment
proxy, no redirects, status <400 -> ok, status and elapsed DTO. Existing
preflight behavior preserved; new qualified flag distinguishes ordinary
typed request from uncertain hold. New snapshot worker accepts only
qualified projected saved proxy text, no DB loader/route. Ordinary invalid
host returns original error DTO with elapsed0 before saved-proxy use.
Credential-bearing URI, query/fragment, control and ambiguous authority
strings held rather than reflected.

Direct HTTPS HF probe uses shared B85 URL validation, all-address public
DNS and kernel opensocket pin, explicit no-proxy/no-redirect/TLS checks.
Real GET forced H1.1 solely for bounded final header proof. It stops curl
from final header callback (deliberate write error with matching status)
before any body callback, distinguishes completed final response vs
partial/transport failure, no body bytes retained. No fake HEAD or Range
semantics. Transport error text is sanitized rather than echoing URL or
curl/reqwest diagnostics. Nonempty selected proxy remains an explicit
operator hold, never silently switches to direct: arbitrary HTTP(S)/SOCKS
proxy may connect or resolve target differently from local pinned DNS and
may expose credentials. This needs separate operator-trusted proxy/identity
and actual tunnel qualification; no local endpoints, test mock or auth
header here. Plain HTTP and other original URL semantics held.

## Whisper model download

Original rust/src/subtitle_model_download_v1.rs snapshot/snapshot_into:
gate before filesystem, model_repository aliases, original raw engine
distinction in safe name, optional name/revision/force, revision and
repo segment validation, then root create/probe/force, settings proxy,
HF base/manifest request, siblings, staging, byte/file loop, sync,
backup/promote/restore/cleanup and dir_bytes receipt. Existing typed
preflight remains unchanged; ordinary pre-filesystem shape flag used by
separate EXCLUDE_FROM_ALL pure Whisper plan. Reuse snapshot_request_tuple
for bounded validated repo/name/revision/force. No root access. Embedding
engine/wrapper belongs to B109; held here. Canonical official
https://huggingface.co/api/models/{repo}/revision/{revision} and
https://huggingface.co/{repo}/resolve/{revision}/{filename} URL generation
from qualified segments; revision slash encoded as one segment, percent
literal re-encoded, UTF8/space/common escaped bytes encoded, no path
normalization. Reserved ASCII/backslash/ambiguous URL crate edge cases
held. Filename max4096/50 components, no dot/dotdot/empty/control/backslash.
Pure plan not actual HTTP or filesystem success; no determined root.

Source-level dormant bounded direct manifest GET (600s, 2MiB receive)
only canonical official host and API revision path, optional qualified
HF Bearer token confined to that host, no redirects or other credential
destination; shares B85 pinned public DNS/TLS. Raw manifest bytes owned
and scrubbed. No route calls it. Future actual worker must first prove
trusted root/destination existence/force, snapshot proxy settings,
HF test override policy and key identity. B109 incremental manifest
plan can be reused after independent real-input review; its current
fixture-only API cannot be promoted as production stream receipt.

## Explicit holds

Both VR_WITH_UNQUALIFIED_WHISPER_DOWNLOAD and
VR_WITH_UNQUALIFIED_SUBTITLE_DIAGNOSTICS numeric==1 required for any HF
transport; neither is enabled by repository targets. No live proxy/network
test. Probe qualification must prove actual header abort/no body retrieval,
status and H1/TLS/DNS pin/no redirects, snapshot credential redaction.
The actual 512GiB/100000-file stream, 10 redirects (HF CDN/signed URLs and
credential stripping), descriptor-relative staging/create_new/collision,
root/path/force/backup/promotion/restore/cleanup/size and uncertain
commit ownership require independent safe FS/egress qualification; no file
operation is implemented/enabled here and no model download success is
claimed. Reuse B109 manifest ledger and existing no-follow primitives
rather than duplicate synthetic outcomes. Actual route auth/raw ingress,
configuration snapshot acquisition, exact Rust URL/serde/error/timeout
behavior and B85/B92/B104 regressions held.
