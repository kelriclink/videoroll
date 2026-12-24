# Knowledge/dictionary raw-path mutation gate (private fixture)

Source review: `rust/src/browser_gateway_v1.rs::legacy_allowed` and
`native_extension` tokenize original URI path into exact static segments;
the standalone Rust service mounts exact Axum paths in
`subtitle_dictionary_v1`, `subtitle_knowledge_read_v1` and guards writes
with V1 write gate and API/HMAC auth as appropriate. Original valid
`POST /subtitle/dictionaries/promote` calls term persistence only after
auth, typed validation and a genuine OpenAI missing-key fallback.
`backend/c/src/http/server.c::vr_lws_callback` uses
`lws_http_get_uri_and_method`, then `contract_path` or service path.
Installed libwebsockets 4.3.5 public HTTP and FILTER_HTTP_CONNECTION
callbacks run after parsing; the latter's header documentation explicitly
says request already received and parsed. No raw request-target token
found in the public API/header inventory. Checking decoded strings is
insufficient to distinguish aliases; trusting a client-provided raw URI
header would not be a gate.

Test `caddy_knowledge_mutation_raw_path_experiment.py` compares actual
original Rust and direct C, not a hand-modeled router. Four backends in
a temporary network namespace, local synthetic PG18 through a private
Unix socket bridge. Distinct namespace and host TCP-unreachability
verified. Caddy 2.11.2 Debian backports package downloaded and SHA256
verified against apt package metadata, extracted privately; not installed.
The test's Caddy config reuses the prior conservative raw syntax allow-list
on `http.request.orig_uri` *before* reverse-proxying to each separate C
upstream. The entire backend is unreachable from the host; the privileged
diagnostic uses nsenter into the specific fixture child only, otherwise
the gateway Unix sockets are the only client-facing entrance.

Actual 1151784f Debug C and original Rust release a829cd4, PG18,
job wc_job_PlgOfbWr4EvcHZlF exit0:

* Direct browser API and standalone HMAC HTTP/1.1 each: all 14
  mutation-alias requests rejected by original Rust (zero writes).
  Eight forms (encoded slash lower/upper case, literal/encoded dot,
  literal/encoded dot-dot, repeated slash and encoded static letter)
  returned C 200 and actually changed the synthetic knowledge DB.
  Two additional direct C malformed paths returned incomplete transport
  (%00 closure and ;extra truncated 400); full row snapshot unchanged.
  Other aliases rejected/no write. This is a real cutover blocker.
* Guarded browser and HMAC, HTTP/1.1 and HTTP/2 h2c each: 28 malformed
  aliases over dictionary promote and generic knowledge create returned
  400, full knowledge/dictionary/source/settings snapshots unchanged
  (112 gate rejects total). Canonical dictionary promote with true query
  containing encoded delimiters succeeded; normalized DB row exactly
  matched original. Missing/wrong auth failed without mutation.
  Canonical generic knowledge create remains 501 and does not write.
* No real keys or provider/model calls. No production service, route,
  configuration, network or registry changes.

This validates a targeted candidate boundary, not a production solution.
Raw checking must occur before Nginx/public /api rewrites, for every
browser alias and internal HMAC entry, and no bypassable backend socket
can exist. The current LWS server still normalizes direct raw paths.
The general write route must stay held until actual ingress deployment
is designed/reviewed and additional transport/raw URI coverage is
qualified, including public aliases, TLS/h2/h3 as applicable, streaming,
and legacy dynamic segments. Do not infer a safe deployment from this
test or enable additional C writes. No route count promotion.
