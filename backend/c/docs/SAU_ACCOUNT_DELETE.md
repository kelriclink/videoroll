# SAU account deletion

The qualified C listeners support these two routes.

| Role | HTTP route | Existing authentication |
| --- | --- | --- |
| API | `DELETE /api/v1/settings/publish/social/accounts/{account_id}` | Application authorization |
| Social publisher | `DELETE /accounts/{account_id}` | Internal service token |

The publisher retains the Rust transaction order. It locks the account row, rejects
missing accounts and unsupported platforms, then checks browser login before
account checking and publish submission. Success makes the account inactive,
clears credentials and resets check state. Account, login and publish history
remain in the database. The API forwards through the existing authenticated SAU
client, which issues one bodyless DELETE for the account.

## Listener configuration

Set `VIDEOROLL_C_SAU_DELETE_PROXY_UID` separately in each role's environment to
the numeric UID of its trusted HTTP intermediary. Leave it unset to keep the
existing default. The opt-in requires `VIDEOROLL_V2_HTTP_SOCKET` on that role and
the absence of an explicit role TCP bind. The proxy UID must be nonroot and
distinct from the C role's effective UID. See the exclusive listener in
[the raw ingress design](RAW_INGRESS_DESIGN.md) for socket ownership and group
requirements. Use a dedicated proxy identity whose credentials are unavailable to
ordinary callers and workers.

The trusted intermediary must inspect the original method and target before any
rewrite or decoding. It must accept only exact uppercase DELETE and the route's
literal path with a lowercase hyphenated UUID, without a query or fragment. It
must reject ambiguous framing and nonempty bodies before forwarding. It must
remove all client-supplied copies of the following headers and create exactly one
copy of each from the validated request.

| Proof header | Value |
| --- | --- |
| `X-VideoRoll-Original-Method` | `DELETE` |
| `X-VideoRoll-Original-Target` | Complete original path, including `/api/v1` on the API hop |

Forward HTTP/1 with that same path and method, no body or transfer encoding and
either no Content-Length or a single value of zero. C checks the Unix peer UID
and matches both proof headers to the route it dispatched. LWS exposes a parsed
target, so the intermediary owns validation of the original request bytes. It
must preserve the route's usual authentication. A TCP connection or unqualified
Unix request cannot call the deletion handler. An authenticated request that
matches either route but does not qualify retains the existing 501 response.
The lowercase hyphenated UUID spelling is an ingress restriction. The original
Rust routes accept additional UUID spellings.

## Upstream choices and rollout

The C API proxy can use an eligible Rust SAU origin through its existing
authenticated client. For a C SAU origin, that client still uses HTTP(S). Point it
at a trusted intermediary which validates the upstream DELETE and independently
produces the proof for `/accounts/{account_id}` on the SAU role's socket. The
browser-facing proof has a different path and cannot be reused. Direct TCP to
C SAU cannot qualify for deletion.

This change supplies the C listener-side checks. It provides no deployed proxy,
service account, group, or socket configuration. Verify the trusted intermediary,
accepted and rejected requests, existing authentication and database behavior in
isolation before enabling either role. Deployment and queue ownership are unchanged.
