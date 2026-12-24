# Publish platforms typed GET preflight (a397d0f4 base)

Source-first comparison: original `rust/src/publish_platforms.rs::read`
calls `settings::effective` which reads the whole stored JSONB as a
serde_json Value via SQLx, defaulting to {} for absent row; then normalizes
Bilibili to its boolean choice or true, three social platform flags false
unless all four SAU settings permit them. Configured SAU separately reads
the whole override Value and only enables literal true flags. C existing
one-statement SQL projection uses the equivalent static defaults/gate but
formerly ignored malformed serde numbers/container depth in unrelated
fields. Original two-read concurrency semantics are not claimed by the
existing C single-snapshot query.

GET-only preflight uses the previous catalog depth/number qualification
limits against the whole JSONB before emitting the DTO: container at
depth127 and known magnitude >=1e309 or <=-1e309 fail generic500, as Rust
deserialization does. Serialized row >2MiB or finite uncertain numeric
extremes beyond ±1e308 fail conservatively with the same generic500 even
if Rust handles them. This is not a hard PostgreSQL memory budget;
JSONB::text can materialize the full row in PG. Neither raw data nor
arbitrary fields are selected into the application. Existing SQL Boolean
projection, gate, missing/default choices, PUT query and advisory-lock
transactions are unchanged.

Existing isolated differential suite now checks GET on both gate states:
absent/null/scalars/array, duplicate-key last-wins JSONB, ignored Unicode
and nested data, depth125/126 vs127/150, ±1e309 overflow and C-only holds,
with complete row fingerprint unchanged. No external or sidecar calls.
The existing PUT checks remain in the same fixture.

Actual strict isolated job wc_job_3KRVRxcGaydbuYFa exited0: both gates typed GET
checks and existing GET/PUT response/persisted-state regression pass. Changed
object compiled with strict C17 warnings-as-errors and linked to privately
copied exact a397d0f4 archives with before/after SHA-256 verification.
Contract audit 217/153 implemented/32 partial/74 allow-list/0 verified unchanged.
