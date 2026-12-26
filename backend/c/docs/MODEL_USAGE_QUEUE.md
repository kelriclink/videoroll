# Private H1 best-effort usage queue (source only)

The original synchronous model_usage_record now uses the same typed
capture/persist implementation as the new asynchronous path. Original
Rust ai_usage.rs counts, host-only provider label, original full model
pricing lookup, Unicode truncation, latency/status/error mapping, pricing
SQL and single ai_usage_events INSERT are preserved. Pricing failure is
still an unpriced attempt, not a failing AI request. No raw prompt, response
body, URL path/query, provider key or cookie is retained.

For a trusted *observed* H1 terminal provider attempt (not a local setup
failure, canceled or pending result), materialize the fixed
bilibili_type_recommend capture. The actual successful envelope must exist;
known observed HTTP/transport/read/invalid JSON/oversized outcomes may
retain the original zero-count policy. Actual successful receipt with
missing usage also retains that original policy; no estimated token count
or synthetic receipt is generated. The route owns its fixed provider/model
authority and must prevent secret reflection in these metadata labels,
and capture at most once per actual attempt. A failed capture is a drop.

A separate trusted startup owner creates a pre-opened, dedicated,
single-short-acquire usage pool and this fixed 64-entry queue. Queue
submission uses trylock once and consumes the capture even if full, stopped,
busy or absent. No database query, wait, thread spawn, retry or transport is
performed by enqueue. Capture preparation before enqueue uses bounded
metadata from the already completed H1 response (ordinary allocation and
host normalization, not a hard realtime guarantee). The already-started
transport initialized libcurl; this is not a new network operation.

The startup owner must drive drain_one from its single externally
supervised consumer, never HTTP/reactor. A dequeue is removed permanently,
then invokes the actual original pricing read and INSERT. No retry even
for uncertain insert outcomes. A drop changes no recommendation result.
The dedicated pool cannot be the recommendation read owner or production
general pool. This queue does not mint pool/credential authority.

Stop prevents new submissions and drains, drops pending remainder at
destruction, and does not pretend to cancel an already-started legacy
write. The owner stops request producers, atomically stops the queue,
waits for its actual consumer to return and joins it, then destroys the
queue and closes the dedicated pool. Destroy fails closed if a drain is
active. Never detach the consumer or free its pool/queue on timeout;
retain a stopped owner if legacy PostgreSQL I/O stalls. Existing blocking
libpq writes mean no hard bounded shutdown guarantee has been established.
A future bounded typed write owner must separately preserve uncertain
commit semantics. No worker is launched or production gate enabled here.
