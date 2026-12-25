# B147 direct pinned HF blob pull stream (source only)

Base B138 5d7d8d1f, B131 staging and B112 typed path/URL. Rust
subtitle_model_download_v1 uses reqwest GET, 600s request timeout,
redirect limit10, same-origin bearer and streamed <=512GiB aggregate.
C draft actual curl_multi GET/pause/read adapter, not a synthetic receipt.
No target enables VR_WITH_UNQUALIFIED_HF_STREAM==1, B112 and B92
numeric flags also required, embedding macro for embedding plan,
real writes env and independently trusted owner + credential binding.
No raw URL or user-selected token accepted. No provider, network, model,
file, process or test call made. Existing normal routes unchanged.

Plan-bound manifest wrapper reuses B112 direct bounded manifest
transport, no redirect; require >=600s remaining in caller deadline and
recheck after return (existing fixed timeout). Blob starts canonical HF resolve URI generated
only by typed plan and validated member. Manual redirects from fully
received verified 301/302/303/307/308 headers, abort before body.
Maximum 10, same overall <=600s absolute deadline; exact official same
origin cache route (/api/resolve-cache/models/) absolute or root-relative
only, no query there. Exact allowlist cdn-lfs.huggingface.co, cdn-lfs.hf.co,
cdn-lfs-us-1.hf.co, cdn-lfs-eu-1.hf.co, cas-bridge.xethub.hf.co; signed query
allowed there, no fragment/userinfo/port/alternate host/HTTP. Irreversible
bearer strip after leaving origin; never re-enter origin. These allowlist
values require actual documented wire qualification later; unknown host
and relative redirect variants are held, not followed. No proxy,
redirect fallback, arbitrary signed URL or credential forwarding.

Every hop re-resolves via B85/B92 existing bounded resolver, all addresses
must be public; pinned CURLOPT_RESOLVE plus exact opensocket validation,
fresh connect/forbid reuse, TLS peer and server name checks, no automatic
redirect/proxy/netrc/cookie. H1 fixed, no HTTP content decoding; strict
final200 framing via one CL or chunked, reject duplicate CL/TE/Location,
CL+TE, Content-Range, nonidentity encoding, incomplete status, unknown
status or trailer. No body received for redirected/error responses.
64KiB bounded pull buffer with CURL_WRITEFUNC_PAUSE, only resume after
empty, bytes-or-EOF read, exact final CURLcode and CL accounting, supplied
per-file remaining budget <=512GiB enforced before buffering. Existing
B131 aggregate ledger still required. Failure never returns complete
receipt; partial already read bytes remain only in future owned stage.
Transport cleanup removes exact easy from multi, frees only confirmed
handles, clears bearer slist/signed URL/location buffer. Unknown cleanup
retains opaque stream for operator, no blind retry.

No real wire proof: actual libcurl pause/redirect/parser semantics,
private TLS fixture, DNS deadlines/reap, signed query/cache destinations,
proxy support (held), credential origin/ownership, actual owner lock,
remaining aggregate passed from B131, raw/auth/DB and caller integration
must be qualified independently. Conservative status/framing/redirect
holds do not equal full Rust parity. No tests, builds or API status.
