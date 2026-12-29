# Selected subscription worker: direct YouTube RSS

This is a private continuation, not an API, generic fetcher, or role activation.
Only startup of the explicitly selected C subscription role may call
`vr_subscription_worker_create`; the existing `source_scanner_enabled` can
suppress the role, never select it. No startup call is added here. The legacy
scanner and B153/B160/B166/B240 draft authorities are unchanged.

- Keep the startup owner, DB pool and atomic stop token alive until all claims
  are released. Serialize all calls on each claim. Obtain due rows through
  `vr_subscription_worker_list` / `vr_subscription_worker_claim`; run separately
  qualified flat providers in `view` order and submit typed results through
  `vr_subscription_worker_flat_attempt`. Nonempty flat results skip RSS.
- Only a claim in the RSS phase and matching its original owner may execute
  `vr_subscription_worker_execute_direct_rss`. Selection projects only presence
  of the canonical proxy setting, falling back to the startup YouTube proxy
  setting if absent; never reads cookies or consumes a proxy URL. When the
  mode is not direct the attempt is not spent. **Do not treat a generic HELD
  as proxy selection**; it can also represent ambiguous or lost ownership.
- DNS uses the fixed `www.youtube.com:443` target with all answers checked;
  [libcurl RESOLVE](https://curl.se/libcurl/c/CURLOPT_RESOLVE.html) uses one
  public pin, [the socket callback](https://curl.se/libcurl/c/CURLOPT_OPENSOCKETFUNCTION.html)
  rejects substitutions, and the kernel peer and TLS verification must match
  before accepting response headers. No ambient proxies, cookies, redirects,
  authentication, or URL settings. The transport uses a fresh HTTPS/H1
  connection, bounded framing and body, and a verified terminal status.
- Exact live finite lease, UUID, token, enabled source, and canonical type/ID
  are checked before and after DNS, immediately before the real socket, after
  the wire exchange, after decoding and during settlement. An attempted RSS
  hold is one-use and cannot be settled or retried on that claim. Use
  `vr_subscription_worker_finish` only for terminal known outcomes, then
  release the in-memory claim. An unresolved lease is left to expire.

Relative to Rust `reqwest`, this implementation intentionally accepts fewer
network results: no H2 or candidate-address fallback, no encoding negotiation,
no implicit close-delimited success or ambiguous/interrupted final body, and
bounded DNS results, headers, body, user agent and structured XML. No live
YouTube availability, edge-side framing, or TLS interoperability is implied
by the synthetic fixtures. The flat downloader, proxy adapter, role startup
and role deployment are separate integrations.
