# Standalone literal H1 SAU account DELETE (source wave)

Base 3ed86a8a. This is an actual private standalone HTTP-to-PostgreSQL
path, not a fabricated driver result. It is **not** a normal LWS route
activation or a full coverage promotion.

## Rust contract and frontend

- `rust/src/sau_account_native_v1.rs` `router`, `authentication`,
  `disable_account`, `account_busy`, `social_platform`: HMAC
  `videoroll-internal-service:v1`, authentication before typed UUID parse
  on the supported resource, account `FOR UPDATE`, only three social
  platforms, exact 404 for unknown/non-social rows.
- `rust/src/sau_login_native_v1.rs` `ensure_not_logging_in` checks
  pending/processing `rust-sau-login` operation by the locked platform
  and account name before the publishing/checking conflict. Soft-disable
  only sets `is_active=false,secrets_encrypted='',check_state='unchecked',
  last_check_message=NULL`. Retain all historical task/job/inbox rows,
  last_checked_at, rotated_at and account ID; replay remains successful
  if no current conflict. No external or browser action.
- `rust/src/social_accounts.rs` `delete_account` uses a distinct
  orchestrator authenticated proxy, with fixed typed URI and service
  HMAC. `src/web/src/pages/SettingsPublishPage.tsx:492` calls that proxy
  after confirmation. That orchestrator entry remains held; this
  standalone service covers the downstream Rust SAU resource only.
- Existing `sau_account_disable_differential.py` provides the typed
  SQL oracle. The new private endpoint shares the exact fixed SQL with
  that existing C core (explicit original public schema).

## New real path

The previous hard-false `sau_account_delete_ingress_qualified()` cannot
be activated from a normalized LWS path. This module adapts the earlier
byte-preserving llhttp private role (36a8c851), rather than bypassing it.
It owns an exact loopback nonblocking listener, checks local/peer
identity, captures physical request/method/header spans, authenticates
fixed HMAC, accepts only one literal DELETE canonical lowercase UUID,
rejects ambiguous framing, nonzero bodies, duplicate credential headers,
forwarded/rewrite headers and known buffered extra bytes. No percent or
dot normalization, request-supplied target endpoint or secret echo.

Startup owns a dedicated trusted configured original database session.
The bodyless request observes parser message completion, then the real
lock/read/busy/update/commit sequence uses nonblocking libpq and a single
absolute monotonic deadline (15 s total request, 6 s for headers; each SQL
statement <=3 s). PG wait/flush/result-read checks actual peer liveness.
Successful response follows exact UPDATE 1, exact COMMIT tag, idle
transaction and live peer. 404/409 known refusals follow ROLLBACK ACK.
Unknown SQL/commit/delivery outcomes close and discard the session
without replay or claiming success. One admitted transaction per owner;
never serve another request after a business attempt. Startup connection
is outside the request deadline; no production runtime/supervisor
integration. Scope assumes trusted local DB/config and dedicated listener
handoff; test driver adds private socket-root/marker/netns checks.

## Build and validation

`VR_WITH_PRIVATE_SAU_DISABLE_H1` defaults OFF, targets noninstalled and
EXCLUDE_FROM_ALL. Requires explicitly reviewed exact libllhttp package
version `VR_SAU_DISABLE_LLHTTP_VERSION` (not proven installed on Link).
No public API registry status change. No CMake configuration, compiler,
SQL, HTTP fixture, production, or deploy run during this source-only wave.

Future isolated fixture:
- target `vr_sau_disable_h1_driver`;
- `tests/sau_account_disable_h1_differential.py --fixture-netns`, with
  `VIDEOROLL_RUST_TEST_BINARY` original standalone guarded SAU example and
  `VIDEOROLL_SAU_DISABLE_H1_FIXTURE` new driver. Private Unix PG container,
  loopback-only netns, synthetic HMAC and account state. Fixture compares
  full rows, statuses/DTOs, replay, priorities, raw aliases, body framing,
  auth, real account lock and immediate/deferred rollback.
- Raw parser readiness, lexical UUID variants, query aliases, broader
  header/Body/typed Rust errors, precommit error wire (private close vs
  original 500), delayed extra/pipelined data, transport loss, concurrent
  login/account write ownership and default production entry remain
  unqualified. No claims of complete parity or normal runtime readiness.

## Fixture ownership correction (source-only)

The dedicated entry is deliberately **synthetic fixture-only**, not a
production trusted-DB handle. Before libpq setup it requires the exact
private /tmp fixture directory, owner-mode root, no-follow PG directory
and socket identity, lowercase marker, exact synthetic password/Unix
URI, no PG environment options, and loopback-only interface inventory.
The connected libpq session must report the expected Unix directory,
postgres database/user/port and the fixed client/server bind-mount socket
pathname. Root/directory/socket identities are rechecked before transaction,
before the account write, and before COMMIT.

The previous marker query on a separate pool is removed. The same
dedicated connection now executes a fixed public marker SELECT FOR SHARE
inside the transaction before any account SQL. A missing/wrong marker
or ownership uncertainty never reaches the account lock or UPDATE; the
session is discarded, with no replay. A successful marker row stays
locked through settlement. The private CMake target now explicitly links
vr_app (config/error symbols).

The differential harness now requires original Rust and private C binary
SHA256 values and an explicit parent-network namespace, uses the B83/B88
owned private PostgreSQL fixture rather than name-only Docker cleanup,
retains the root on uncertain role/container cleanup, and traces/reaps
each actual Rust/C role with the exact B88 process ownership checks.
Raw receive and port/lock-holder line reads are bounded. The interactive
lock holder is constrained to the checked private container ID and owned
process group. New wrong-marker test expects private close and process
failure with identical account/ledger bytes. No build or fixture was run;
the revised invocation also requires --parent-netns, --rust-sha256 and
--c-sha256. Production integration still requires independently qualified
startup/DB ownership and a non-fixture controller; this code must not
be pointed at production.
