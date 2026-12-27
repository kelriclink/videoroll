# H1 fixed recommendation read owner (source only)

The old pool acquisition and transaction API remains unchanged for normal
callers except that a permanently discarded NULL slot is no longer leased.
The new API accepts only a pre-opened single connection pool exclusively
managed by the trusted recommendation worker. It uses a trylock once,
never waits for the pool mutex or creates/reconnects a connection in the
request. It holds that private pool mutex while the read-only session is
active and releases it directly, not via the legacy blocking reacquire.
The caller must exclude normal pool users and pool close, complete the
session on the same thread, and hold cancellation/stopping pointer lifetime
until finish/abort. It is not a general-purpose pooled transaction API.

Actual wire operations use nonblocking libpq and the existing socket;
a single absolute CLOCK_MONOTONIC deadline and at most 20ms poll intervals
cover setup, every query and read-only rollback. The fixed transaction
starts REPEATABLE READ READ ONLY, then fixed pg_catalog,public search_path, local statement timeout and parameter
logging suppression. There is no raw SQL, arbitrary settings key, INSERT
or COMMIT. The named IDs implement H1 cookie projection (only encoded
cookie fields), selected provider bounds and profile, exact provider/model
preflight, matching selected credential, and the same canonical task tag
summary. Every relation is public.app_settings; built-in function/type and
C collation names are explicitly pg_catalog qualified (no temporary table
shadow or locale-equivalent selected IDs/URL). Cookie fields are string/null
only, with each encoded value limited to 64KiB before transfer.
Credential is selectable only after the actual positive selector
result in the same snapshot. The trusted route must additionally bind the
selected strings to its exact qualified owner/endpoint; these enums alone
cannot grant credential authority. Whole-Value UTF8/shape/RawValue guards
precede projection; unknown shapes remain held.

The command that fails, times out, is canceled, gets an unexpected result,
or cannot positively drain is never retried. Its exact connection is
removed from the pool, its owned socket shut down, and libpq finishes the
connection. No blocking cancel, ROLLBACK retry on a pending connection, or
reconnect is attempted. A read-only successful finish gets an actual
ROLLBACK acknowledgement and idle status before returning to the pool.
The failed dedicated pool may require replacement outside the request
by its authorized owner. A successful result handle owns only a PGresult
and never leases the pool beyond the session.

This is bounded network/pool-wait execution, not a hard real-time
guarantee against scheduling, allocator, TLS/library or CPU stalls. The
database and library are trusted private dependencies; the SQL identities
and aggregate result checks bound the supported result shapes, not a
malicious server's protocol traffic. No production ingress, credential
grant, pool provisioning or migration coverage promotion is added here.
