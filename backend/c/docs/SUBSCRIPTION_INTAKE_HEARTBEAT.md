# Subscription intake heartbeat

Rust keeps the scan lease alive while checking for existing videos and creating
tasks (`rust/src/sources.rs`, `scan_claimed`). The C worker checks cooperatively
between transactions. A zero-initialized `vr_intake_heartbeat` belongs to one
claim. Call `vr_intake_heartbeat_start` before writing a claim or renewing it.
Retain the new schedule only if the database commit is acknowledged.
Do not restart it just because feed processing is complete.

Check before each dedupe batch, before each selected item and before settlement,
outside open transactions. `WAIT` skips renewal, **not** the normal ownership
checks. `RENEW` remains due on repeated checks. Only `start` in the synchronous
renewal path sets a new deadline, relative to its own monotonic sample.
Use the existing fenced SQL. On failure or uncertain commit,
abandon the claim without replay or unlock. `HELD` is terminal, including
cancellation, invalid clocks, regression and deadline overflow.

The worker accepts effective TTLs of 60–3600 seconds, so Rust's integer
`(ttl / 3).clamp(15, 60)` gives 20–60 seconds. No thread renews a blocked
transaction. The database still decides whether the lease is live. No timer
result grants permission to enqueue, access a provider, or start a scanner.

Offline test (repository root, C11 and GNU-compatible linker, no DB or network):

```sh
sh backend/c/tests/subscription_intake_heartbeat/run.sh
```

The [subscription worker PG18 test](SUBSCRIPTION_WORKER.md) also exercises
the real write path with a single connection. It advances the test clock over
two dedupe pages (500 + 1 entries) and one task write, and checks cancellation,
a replacement owner and a lost renewal COMMIT acknowledgement independently.
