# Private orchestrator SAU account DELETE (source-only)

Rust `social_accounts.rs::delete_account` extracts Path<Uuid> and invokes
the configured sidecar DELETE /accounts/{id}; it does not read or mutate
the control-plane database. Its `call` checks a trusted origin and fixed
relative resource path, adds the derived v1 HMAC, disables redirects,
has a 30-second timeout, limits the response to 256KiB and maps sidecar
errors. `SettingsPublishPage.tsx:480–500` confirms discarding encrypted
login state and sends a bodyless HTTP DELETE to the orchestrator.
The actual standalone `sau_account_native_v1::disable_account/account_busy`
takes the account row lock, checks social platform, active login and
submission/checking state, soft-disables account and clears credentials.
That transaction is already represented by the separate private standalone
SAU SQL fixture; this proxy does not duplicate it or bypass the sidecar.

The new explicit noninstalled EXCLUDE_FROM_ALL target
`VR_WITH_PRIVATE_SAU_DELETE_PROXY=ON` (OFF by default) and reviewed
`VR_SAU_DELETE_PROXY_LLHTTP_VERSION` builds an independent
`vr_sau_delete_proxy_private` first hop. The reviewed raw standalone H1
parser is shared at compile time, with the fixture SQL role compiled out.
It accepts one independently provisioned exact loopback listener FD and
explicit startup gate `VIDEOROLL_C_SAU_DELETE_PROXY=true`. It freezes
literal local sidecar origin, distinct API token and actual service HMAC
secret from trusted startup config, never from request headers. Only
`DELETE /api/v1/settings/publish/social/accounts/{canonical lowercase UUID}`
with bodyless complete physical HTTP frame, singleton selected v2 token
or Authorization Bearer (presence precedence), no cookie auth, query,
percent alias, traversal, upgrade or pipelined extra bytes can reach
the sidecar. Cookie auth and broader canonicalization remain held, not
a production LWS authority or full browser-auth claim. No normal
orchestrator route/gate is activated.

Transport independently reconstructs `http://127.0.0.1:<configured-port>/accounts/<id>`,
checks exact actual socket address and port before dial (no DNS/proxy),
direct real one-shot HTTP DELETE with HMAC and no body, no redirects,
fresh connection and no reuse. The configured port may not be the owner
listener port. Each request has a 40-second absolute H1 budget and the
upstream phase is capped at the lesser of remaining budget or 30 seconds,
with cancellation/peer-disconnect watch and bounded response. Only
actual HTTP 200 and exact parsed one-field `{"ok":true}` receipt succeeds;
no synthetic positive result. Rust 401/403, known missing/busy responses
map to matching outer DTOs including nested prefixes. Unknown errors or
ambiguous responses return generic 502 only if current peer permits it;
no arbitrary upstream error detail/credential reflection. Owner retires
on one business attempt, never retries or substitutes local state.
Disconnect or missing ACK does not assert rollback of a sidecar effect.
The intended deployment's local Rust/SAU process identity and first-hop
supervisor are independently trusted operator responsibilities, not minted
automatically by this target.

Current status: source coverage partial, inventory-only. Public normal
LWS gate remains hard-off; operator fixture or trusted first-hop must
still explicitly qualify actual HTTP/Rust-sidecar behavior. No build,
test, network interaction, actual sidecar mutation, or production
deployment was performed. Source fixture uses a synthetic loopback
sidecar, not real credentials or a browser; future positive SQL test
must use the separate private owned SAU role against disposable PG.
