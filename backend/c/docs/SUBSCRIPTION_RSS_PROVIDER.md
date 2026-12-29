# Native subscription RSS provider

The private `subscription_rss_provider` API is built into `vr_services`. It
fetches channel/playlist feed metadata only: one GET to the exact derived
`https://www.youtube.com/feeds/videos.xml?channel_id=…` or `?playlist_id=…`,
then decodes that completed delivery with the existing Expat Atom parser. The
adapter neither launches flat discovery nor downloads media. Adding it to the
library does not start subscriptions or change the resident scheduler.

## Caller and deployment contract

1. A trusted deployment or scheduler owner must separately authorize a local
   HTTP CONNECT listener on **exactly** `127.0.0.1:<port>`. The owner must know
   that the listener is trusted and remains under its control for the lifetime
   of the provider. Neither a subscription, a route parameter, nor the stored
   YouTube settings may supply the authority. This adapter does not verify
   which daemon owns the port or how it dials the origin, only the kernel and
   libcurl peer of the tunnel and the origin TLS/HTTP response.
2. Initialize a NULL provider with `vr_subscription_rss_provider_init` using the
   existing configuration, DB, and separately authorized port. The normalized
   stored proxy takes precedence; when absent, the existing `youtube_proxy`
   configuration applies. A mismatch, no proxy, enabled or ambiguous cookies,
   and enabled or malformed compatibility mode all fail initialization. This
   settings read happens before any transfer deadline and neither decrypts
   cookies nor opens a cookie file.
3. Only pass a canonical RSS-phase intent to `vr_subscription_rss_provider_read`
   and start with an empty feed. Before consuming `OK` or recording `FAILED`,
   recheck the source, lease, and phase, including freshness/cancellation. `OK`
   can be a legitimately empty Atom feed. `FAILED` is an authenticated origin
   4xx/5xx or a classified parse failure. `HELD` and `INTERNAL` are not ordinary
   failure or empty-feed events and must not settle the phase. Release the
   owned feed and provider after use.

A connection proves the loopback peer via the actual socket and libcurl, uses
CONNECT to `www.youtube.com:443`, and verifies the origin certificate and host
before accepting an HTTP/1.x result. No cookies, credentials, redirects, ambient
proxy, fallback path or direct socket is used. Connect budget is 3 s; the read
and publication of a parse result share an 8 s monotonic budget. Origin headers
are bounded to 32 KiB and 256 fields; body to 2 MiB. A successful response needs
a completed explicit length or chunked body with identity encoding. A clean 204
reaches the parser as empty bytes, which is not a valid Atom feed. Partial,
close-framed, ambiguous, and redirected responses hold.

## Remaining Rust parity limits

The Rust RSS path uses a 20 s request timeout, accepts other explicitly
configured proxy forms and unproxied operation, and supports a user-agent
override. This adapter intentionally supports only the separately authorized
IPv4 loopback CONNECT mode, fixed user agent, and stricter response framing and
outcome classification. It does not enable the separate B153 direct RSS egress
path: that path still lacks an authorized production DNS/socket owner. Neither
ambient settings nor a DB proxy alone should be used to fill that gap.

## Local checks

From the repository root:

```sh
sh backend/c/tests/subscription_rss_provider.sh
cmake -S backend/c -B /tmp/vr-rss-build -DVR_WITH_BACKEND_LIBRARIES=ON
cmake --build /tmp/vr-rss-build --target vr_services
```

The fixture replaces DB queries and links the production settings, libcurl and
Expat code (but no cookie decryption implementation). Its TLS listener runs in
private Linux user, mount, and network namespaces with only loopback; a
temporary CA bundle is bound over the curl default only in that mount namespace.
It never contacts YouTube or a production proxy or DB.
